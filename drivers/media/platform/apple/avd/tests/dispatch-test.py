#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Exercise production submission/retirement with a strict fake m2m scheduler.

The boundary rejects job_finish on HOLD_CAPTURE queues and a finish for any
context other than the running one. PM, work scheduling and codec preparation
are fixtures; avd_queue_submit_work(), avd_retire() and slot helpers are real.
"""
import os
from pathlib import Path
import hashlib
import re
import subprocess
import sys

HERE = Path(__file__).resolve().parent
ROOT = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else HERE.parent
CORE = Path(sys.argv[3]).resolve() if len(sys.argv) > 3 else ROOT.parents[4] / 'drivers/media/v4l2-core/v4l2-mem2mem.c'
from host_source import function

PRELUDE = r'''
#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <unistd.h>
#include <linux/types.h>
#include <linux/errno.h>
#include <media/videobuf2-v4l2.h>
#define AVD_H_
#define AVD_QUEUE_H_
#define AVD_MAX_FRAMES 16
#define AVD_MAX_REFS 16
#define VIDEO_MAX_PLANES 8
#define DMA_RESV_USAGE_WRITE 0
#define VB2_V4L2_FL_SUPPORTS_M2M_HOLD_CAPTURE_BUF 1
#define V4L2_BUF_FLAG_M2M_HOLD_CAPTURE_BUF 1
#define AVD_FRAME_TIMEOUT 2000
#define AVD_RECOVER_GAP_MS 20
#define AVD_STORM_MAX 2
#define AVD_STORM_WINDOW 60000
#define AVD_POWER_CYCLE_REST 1000
#define msecs_to_jiffies(x) (x)
#define AVD_CTX_MAX_HW_ERRORS 1
#define AVD_PROGRAM_SIZE 4096
#define GFP_KERNEL 0
#define dma_wmb() ((void)0)
#define dma_rmb() ((void)0)
#define system_dfl_wq NULL
#define time_before(a,b) ((long)((a)-(b))<0)
#define time_after(a,b) time_before(b,a)
#define WRITE_ONCE(a,b) __atomic_store_n(&(a), (b), __ATOMIC_RELEASE)
#define READ_ONCE(v) __atomic_load_n(&(v), __ATOMIC_ACQUIRE)
#define max(a,b) ((a)>(b)?(a):(b))
static bool warn_on(bool v) { assert(!v);return v; }
#define WARN_ON(v) warn_on(!!(v))
#define container_of(p,t,m) ((t *)((char *)(p)-offsetof(t,m)))
static __thread int tls_queue_mutex_depth;
static inline void fake_spin_lock(pthread_mutex_t *l) { assert(!pthread_mutex_lock(l)); }
static inline void fake_spin_unlock(pthread_mutex_t *l) { assert(!pthread_mutex_unlock(l)); }
static inline void fake_mutex_lock(pthread_mutex_t *l) { assert(!pthread_mutex_lock(l)); tls_queue_mutex_depth++; }
static inline void fake_mutex_unlock(pthread_mutex_t *l) { assert(tls_queue_mutex_depth > 0); tls_queue_mutex_depth--; assert(!pthread_mutex_unlock(l)); }
#define spin_lock_irqsave(l,f) do { fake_spin_lock(l); (f)=0; } while(0)
#define spin_unlock_irqrestore(l,f) do { fake_spin_unlock(l); (void)(f); } while(0)
#define mutex_lock(l) fake_mutex_lock(l)
#define mutex_unlock(l) fake_mutex_unlock(l)
#define dev_err(d,...) ((void)(d))
#define dev_warn(d,...) ((void)(d))
#define dev_warn_once(d,...) ((void)(d))
static unsigned long jiffies=1;
static void msleep(unsigned int ms) { assert(ms==20);jiffies+=ms; }
struct device { int unused; };
struct work_struct { int unused; };
struct dma_fence;
struct dma_fence_ops {
 const char *(*get_driver_name)(struct dma_fence *fence);
 const char *(*get_timeline_name)(struct dma_fence *fence);
};
struct dma_fence {
 int refcount;
 int error;
 bool signaled;
 u64 context;
 u64 seqno;
 pthread_mutex_t lock;
 pthread_cond_t cond;
};
struct dma_resv {
 pthread_mutex_t lock;
 bool locked;
 unsigned int fences_added;
 bool fail_reserve;
 int force_deadlk_once;
 struct dma_fence *last_fence;
};
struct dma_buf {
 struct dma_resv *resv;
 int refcount;
};
struct ww_class { int unused; };
struct ww_acquire_ctx { bool active; bool done; unsigned int acquired; };
static struct ww_class reservation_ww_class;
static unsigned int live_fences, signalling_calls;
static void (*on_resv_lock_hook)(void);
static void *kzalloc(size_t n, int flags) { (void)flags; return calloc(1, n); }
static void get_dma_buf(struct dma_buf *dbuf) { assert(dbuf && dbuf->refcount > 0); __atomic_add_fetch(&dbuf->refcount, 1, __ATOMIC_SEQ_CST); }
static void dma_buf_put(struct dma_buf *dbuf) { assert(dbuf && __atomic_sub_fetch(&dbuf->refcount, 1, __ATOMIC_SEQ_CST) >= 1); }
static void dma_fence_init64(struct dma_fence *f, const struct dma_fence_ops *ops, void *lock, u64 ctx, u64 seqno)
{
 (void)ops; (void)lock;
 f->refcount = 1; f->error = 0; f->signaled = false; f->context = ctx; f->seqno = seqno;
 pthread_mutex_init(&f->lock, NULL); pthread_cond_init(&f->cond, NULL);
 __atomic_add_fetch(&live_fences, 1, __ATOMIC_SEQ_CST);
}
static struct dma_fence *dma_fence_get(struct dma_fence *f)
{
 assert(f && __atomic_add_fetch(&f->refcount, 1, __ATOMIC_SEQ_CST) > 1);
 return f;
}
static void dma_fence_put(struct dma_fence *f)
{
 if (!f) return;
 int left = __atomic_sub_fetch(&f->refcount, 1, __ATOMIC_SEQ_CST);
 assert(left >= 0);
 if (!left) {
  pthread_cond_destroy(&f->cond);
  pthread_mutex_destroy(&f->lock);
  __atomic_sub_fetch(&live_fences, 1, __ATOMIC_SEQ_CST);
  free(f);
 }
}
static void dma_fence_set_error(struct dma_fence *f, int err) { assert(f && !f->signaled); f->error = err; }
static bool dma_fence_begin_signalling(void) { __atomic_add_fetch(&signalling_calls, 1, __ATOMIC_SEQ_CST); return false; }
static void dma_fence_end_signalling(bool cookie) { assert(!cookie); }
static void dma_fence_signal(struct dma_fence *f)
{
 pthread_mutex_lock(&f->lock);
 f->signaled = true;
 pthread_cond_broadcast(&f->cond);
 pthread_mutex_unlock(&f->lock);
}
static void dma_fence_wait_host(struct dma_fence *f)
{
 pthread_mutex_lock(&f->lock);
 while (!f->signaled)
  pthread_cond_wait(&f->cond, &f->lock);
 pthread_mutex_unlock(&f->lock);
}
static void ww_acquire_init(struct ww_acquire_ctx *ctx, struct ww_class *cls)
{
 (void)cls; assert(!tls_queue_mutex_depth);
 ctx->active = true; ctx->done = false; ctx->acquired = 0;
}
static void ww_acquire_done(struct ww_acquire_ctx *ctx) { assert(ctx->active && !ctx->done); ctx->done = true; }
static void ww_acquire_fini(struct ww_acquire_ctx *ctx) { assert(ctx->active); ctx->active = false; }
static int dma_resv_lock(struct dma_resv *resv, struct ww_acquire_ctx *ctx)
{
 assert(!tls_queue_mutex_depth);
 if (on_resv_lock_hook) {
  void (*hook)(void) = on_resv_lock_hook;
  on_resv_lock_hook = NULL;
  hook();
 }
 if (ctx && resv->force_deadlk_once && ctx->acquired > 0) {
  resv->force_deadlk_once = 0;
  return -EDEADLK;
 }
 assert(!pthread_mutex_lock(&resv->lock));
 assert(!resv->locked);
 resv->locked = true;
 if (ctx) ctx->acquired++;
 return 0;
}
static void dma_resv_lock_slow(struct dma_resv *resv, struct ww_acquire_ctx *ctx)
{
 assert(!tls_queue_mutex_depth && ctx && ctx->active && !ctx->done);
 assert(!pthread_mutex_lock(&resv->lock));
 assert(!resv->locked);
 resv->locked = true;
 ctx->acquired++;
}
static void dma_resv_unlock(struct dma_resv *resv)
{
 assert(resv->locked);
 resv->locked = false;
 assert(!pthread_mutex_unlock(&resv->lock));
}
static int dma_resv_reserve_fences(struct dma_resv *resv, unsigned int num)
{
 assert(resv->locked && num == 1);
 return resv->fail_reserve ? -ENOMEM : 0;
}
static void dma_resv_add_fence(struct dma_resv *resv, struct dma_fence *fence, int usage)
{
 (void)usage; assert(resv->locked);
 resv->fences_added++;
 if (resv->last_fence)
  dma_fence_put(resv->last_fence);
 resv->last_fence = dma_fence_get(fence);
}
struct vb2_plane { struct dma_buf *dbuf; };
struct vb2_buffer {
 struct { void *req; } req_obj;
 bool h264_intra;
 unsigned int num_planes;
 struct vb2_plane planes[VIDEO_MAX_PLANES];
};
struct vb2_v4l2_buffer { unsigned int flags; bool is_held; int done; enum vb2_buffer_state result;
 struct vb2_buffer vb2_buf;
};
#define vb2_to_avd_decoded_buf(b) (b)
#define V4L2_PIX_FMT_H264_SLICE 1
struct avd_ctx;
struct avd_dev;
struct avd_buf { void *cpu; size_t size; };
static const struct dma_fence_ops avd_fence_ops = {};
'''

BOUNDARY = r'''
struct fake_m2m {
 struct { struct { unsigned int subsystem_flags; } q; } out_q_ctx;
 struct vb2_v4l2_buffer *src,*dst;
 struct avd_ctx *ctx;
 void *priv;
};
#define v4l2_m2m_ctx fake_m2m
struct v4l2_m2m_dev { struct fake_m2m *curr_ctx; pthread_mutex_t job_spinlock; };
static struct v4l2_m2m_dev core;
struct avd_codec_frame_ops {
 int (*prepare)(struct avd_ctx *,struct avd_frame *);
 void (*retire)(struct avd_ctx *,struct avd_frame *,enum vb2_buffer_state);
};
struct avd_coded_fmt_ops {
 bool (*ready)(struct avd_ctx *);
 void (*vp_done)(struct avd_ctx *,struct vb2_v4l2_buffer *);
 int (*start)(struct avd_ctx *);
 int (*run)(struct avd_ctx *);
 void (*done)(struct avd_ctx *,struct vb2_v4l2_buffer *,struct vb2_v4l2_buffer *,enum vb2_buffer_state);
};
struct format { unsigned int fourcc; const struct avd_codec_frame_ops *frame_ops; const struct avd_coded_fmt_ops *ops; };
struct avd_ctx {
 struct avd_dev *dev; struct { struct fake_m2m *m2m_ctx; } fh;
 const struct format *coded_fmt_desc; struct work_struct submit_work;
 bool draining,broken,frame_refused; unsigned int hw_errors,max_frames,vp_overlap_hold; enum avd_frame_dep next_dep;
 bool session_started; u64 session_generation;
 u64 fence_context, fence_seqno;
 u32 width,height;
 struct { struct { struct { u32 width,height; } pix_mp; } fmt; } coded_fmt,decoded_fmt;
 struct avd_buf inst; u32 fifo_size;
 int ctrl_hdl;
 struct avd_ctx *queue_node;
};
struct avd_variant { size_t fp_size; };
struct avd_backend_ops {
 int (*session_start)(struct avd_ctx *);
 void (*session_stop)(struct avd_ctx *);
 void (*abort)(struct avd_ctx *);
 int (*submit)(struct avd_dev *,struct avd_frame *);
};
struct avd_dev {
 const struct avd_variant *variant;
 const struct avd_backend_ops *backend; u64 fw_generation;
 struct avd_frame frames[AVD_MAX_FRAMES]; struct avd_buf *frame_fp[AVD_MAX_FRAMES];
 struct avd_ctx *deferred_ctx, *contexts, *compat_active, *compat_ctx; struct avd_frame *building;
 unsigned int inflight; u64 frame_seq; bool compat_held,compat_pp_kicked,stopping,faulted;
 unsigned long rest_until,last_recover,storm_start; unsigned int storm_count;
 struct { const void *perf_ops; int idle_wait; } pm;
 struct work_struct queue_work; pthread_mutex_t queue_lock,queue_mutex; struct device *dev; void *m2m_dev;
 struct { bool failed; } *qfw;
};
#define list_for_each_entry(item, head, link) \
 for ((item) = *(head); (item); (item) = (item)->link)
static struct avd_ctx *running;
static unsigned int finishes,raw_finishes,pm_refs;
static int prepare_result,pm_error,send_result,wake_error;
static unsigned int wakes,irq_enables;
static int avd_pm_recover(struct avd_dev *d) { assert(pm_refs);assert(!d->last_recover||jiffies-d->last_recover>=20);wakes++;return wake_error; }
static int avd_pm_park(struct avd_dev *d) { return avd_pm_recover(d); }
static void avd_pm_enable_irq(struct avd_dev *d) { (void)d;irq_enables++; }
static u32 send_tags[64];static unsigned int send_count;
static unsigned int capacity=1;
static struct vb2_v4l2_buffer *v4l2_m2m_next_src_buf(struct fake_m2m *m) { return m->src; }
static unsigned int v4l2_m2m_num_src_bufs_ready(struct fake_m2m *m) { return m->src ? 1U : 0U; }
static struct vb2_v4l2_buffer *v4l2_m2m_next_dst_buf(struct fake_m2m *m) { return m->dst; }
static struct vb2_v4l2_buffer *v4l2_m2m_src_buf_remove(struct fake_m2m *m) {
 struct vb2_v4l2_buffer *b=m->src;m->src=NULL;return b;
}
static struct vb2_v4l2_buffer *v4l2_m2m_dst_buf_remove(struct fake_m2m *m) {
 struct vb2_v4l2_buffer *b=m->dst;m->dst=NULL;return b;
}
static void finish(struct fake_m2m *m) {
 assert(running==m->ctx&&core.curr_ctx==m);running=NULL;core.curr_ctx=NULL;finishes++;
}
static bool _v4l2_m2m_job_finish(struct v4l2_m2m_dev *d,struct fake_m2m *m)
{ assert(d==&core);finish(m);return true; }
static void v4l2_m2m_schedule_next_job(struct v4l2_m2m_dev *d,struct fake_m2m *m)
{ (void)d;assert(!m->src&&(!m->dst||m->dst->is_held)); }
#define EXPORT_SYMBOL_GPL(f)
static void __attribute__((unused)) v4l2_m2m_job_finish(void *d,struct fake_m2m *m) {
 (void)d; assert(!(m->out_q_ctx.q.subsystem_flags&VB2_V4L2_FL_SUPPORTS_M2M_HOLD_CAPTURE_BUF));
 raw_finishes++; finish(m);
}
static void v4l2_m2m_buf_done(struct vb2_v4l2_buffer *b,enum vb2_buffer_state s)
{ assert(b && !b->done); b->done++; b->result=s; }
struct vb2_queue { unsigned int type; struct avd_ctx *ctx; };
#define V4L2_TYPE_IS_OUTPUT(type) ((type) == 1)
#define V4L2_TYPE_IS_CAPTURE(type) (!V4L2_TYPE_IS_OUTPUT(type))
#define avd_coded_fmt_desc format
#define avd_fifo_size(width,height) ((width)*(height))
static struct avd_ctx *vb2_get_drv_priv(struct vb2_queue *vq) { return vq->ctx; }
static void v4l2_m2m_buf_copy_metadata(void *s,void *d) { (void)s;(void)d; }
static unsigned int req_completes;
static void *last_req, *last_req_hdl;
static void v4l2_ctrl_request_complete(void *r,void *h)
{ if (!r) return; assert(h); req_completes++; last_req=r; last_req_hdl=h; }
static int v4l2_ctrl_request_setup(void *r,void *h) { (void)r;(void)h; return 0; }
static unsigned int avd_max_inflight(struct avd_dev *d) { (void)d; return capacity; }
static bool apple_backend;
static bool avd_backend_is_apple(struct avd_dev *d) { (void)d; return apple_backend; }
static int pm_runtime_resume_and_get(void *d) { (void)d; if(pm_error)return pm_error; pm_refs++;return 0; }
static void pm_runtime_mark_last_busy(void *d) { (void)d; }
static void pm_runtime_put_autosuspend(void *d) { (void)d; assert(pm_refs);pm_refs--; }
static void avd_pm_queue_changed(struct avd_dev *d) { (void)d; }
static void avd_pm_drain_begin(struct avd_dev *d) { (void)d; }
static void avd_pm_drain_end(struct avd_dev *d) { (void)d; }
/* The cases here drain a stream that has no frame in flight. */
#define wait_event_timeout(w,condition,timeout) assert(condition)
static void avd_frame_put_refs(struct avd_frame *f) { (void)f; }
static bool avd_dst_reuse_waits(struct avd_ctx *c, struct vb2_v4l2_buffer *b) { (void)c; (void)b; return false; }
static unsigned int perf_starts,perf_idles;
static u32 last_perf_width,last_perf_height;
static unsigned int last_perf_inflight;
static u32 fmt_width(struct avd_ctx *c) { return c->width ? c->width : 1920; }
static u32 fmt_height(struct avd_ctx *c) { return c->height ? c->height : 1080; }
static void avd_pm_perf_frame_start(struct avd_dev *d,u32 width,u32 height,
 unsigned int inflight)
{
 assert(d && d->pm.perf_ops); perf_starts++;
 last_perf_width=width; last_perf_height=height;
 last_perf_inflight=inflight;
}
static void avd_pm_perf_idle(struct avd_dev *d) { assert(d && !d->inflight); perf_idles++; }
static void mod_delayed_work(void *w,void *v,int t) { (void)w;(void)v;(void)t; }
static void queue_delayed_work(void *w,void *v,int t) { (void)w;(void)v;(void)t; }
static int alloc_result=-ENOMEM;
static int avd_buf_alloc(struct avd_dev *d,struct avd_buf *b,size_t n) { (void)d;(void)b;(void)n;return alloc_result; }
static void avd_buf_free(struct avd_dev *d,struct avd_buf *b) { (void)d;(void)b; }
static void *devm_kzalloc(void *d,size_t n,int f) { (void)d;(void)f;return calloc(1,n); }
static int transport_submit(struct avd_dev *d,struct avd_frame *f) {
 (void)d;if(!send_result)send_tags[send_count++]=f->tag;return send_result;
}
static int codec_prepare(struct avd_ctx *c,struct avd_frame *f) { (void)c;(void)f;return prepare_result; }
void avd_job_finish(struct avd_ctx *c,enum vb2_buffer_state state);
static int codec_run(struct avd_ctx *c) {
 if(!prepare_result&&(c->fh.m2m_ctx->src->flags&V4L2_BUF_FLAG_M2M_HOLD_CAPTURE_BUF))
  avd_job_finish(c,VB2_BUF_STATE_DONE);
 return prepare_result;
}
'''

WORKER_BOUNDARY = r'''
#define to_delayed_work(work) (work)
#define AVD_RETRY_DELAY 1
#define min(a,b) ((a)<(b)?(a):(b))
#define time_after(a,b) time_before(b,a)
static void (*timeout_hook)(struct avd_frame *f);
#define avd_qfw_debug(d,f,msg) do { (void)(f);if (timeout_hook) timeout_hook(f); } while (0)
#define schedule_work(work) abort()
#define v4l2_m2m_try_schedule(ctx) ((void)(ctx))
'''

MAIN = r'''
static void submit(struct avd_ctx *c) { assert(!running);running=c;core.curr_ctx=c->fh.m2m_ctx;avd_queue_submit_work(&c->submit_work); }
static struct avd_frame *owned(struct avd_dev *d,struct avd_ctx *c) {
 for(unsigned int i=0;i<16;i++)if(d->frames[i].ctx==c&&d->frames[i].state!=AVD_FRAME_FREE)return &d->frames[i];
 return NULL;
}
static void complete(struct avd_dev *d,struct avd_ctx *c,int status) {
 struct avd_frame *f=owned(d,c);assert(f);f->state=AVD_FRAME_DONE;f->status=status;avd_retire(d);
}
static void check_held_reset(void)
{
 static const struct avd_backend_ops backend={.submit=transport_submit};
 static const struct avd_coded_fmt_ops ops={.run=codec_run};
 static const struct format fmt={.ops=&ops};
 struct avd_dev d={.m2m_dev=&core,.backend=&backend};
 struct fake_m2m m={.out_q_ctx.q.subsystem_flags=VB2_V4L2_FL_SUPPORTS_M2M_HOLD_CAPTURE_BUF};
 struct avd_ctx c={.dev=&d,.fh.m2m_ctx=&m,.coded_fmt_desc=&fmt,.session_started=true};
 struct avd_buf programs[2]={};
 struct vb2_v4l2_buffer previous_src={},previous_dst={},next_dst={};
 struct vb2_v4l2_buffer next_src={.flags=V4L2_BUF_FLAG_M2M_HOLD_CAPTURE_BUF};
 struct vb2_v4l2_buffer fresh_src={},fresh_dst={};
 struct vb2_queue capture={.ctx=&c};
 unsigned int completed_before=finishes;

 d.contexts=&c;
 m.ctx=&c;
 m.priv=&c;
 for (unsigned int i=0;i<2;i++) {
  d.frames[i].idx=i;
  d.frames[i].prog=&programs[i];
 }
 capacity=2;
 wake_error=0;
 m.src=&previous_src;m.dst=&previous_dst;submit(&c);
 m.src=&next_src;m.dst=&next_dst;submit(&c);
 assert(d.inflight==2&&pm_refs==2&&d.frames[1].state==AVD_FRAME_DONE);
 assert(!next_src.done&&!next_dst.done);
 jiffies=d.frames[0].deadline;
 avd_queue_worker(&d.queue_work);
 assert(previous_src.done==1&&previous_src.result==VB2_BUF_STATE_ERROR);
 assert(previous_dst.done==1&&previous_dst.result==VB2_BUF_STATE_ERROR);
 assert(next_src.done==1&&next_src.result==VB2_BUF_STATE_DONE);
 assert(!next_dst.done&&next_dst.is_held&&m.dst==&next_dst);
 assert(!running&&!d.inflight&&!pm_refs&&finishes==completed_before+2);
 assert(c.broken&&!c.session_started);
 avd_m2m_queue_cleanup(&capture,VB2_BUF_STATE_ERROR);
 assert(next_dst.done==1&&next_dst.result==VB2_BUF_STATE_ERROR&&!m.dst);
 /* STREAMON supplies a fresh codec context and an unused CAPTURE buffer. */
 c.broken=false;c.hw_errors=0;
 m.src=&fresh_src;m.dst=&fresh_dst;submit(&c);complete(&d,&c,0);
 assert(fresh_src.done==1&&fresh_src.result==VB2_BUF_STATE_DONE);
 assert(fresh_dst.done==1&&fresh_dst.result==VB2_BUF_STATE_DONE);
 assert(!running&&!d.inflight&&!pm_refs&&finishes==completed_before+3);
 puts("PASS: firmware reset preserves accepted HOLD slice through capture cleanup and restart");
}

/* Only a picture the decoder itself failed stops a stream. */
struct stop_fixture {
 struct avd_dev d;
 __typeof__(*((struct avd_dev *)0)->qfw) qfw;
 struct avd_buf programs[4];
 struct fake_m2m m[2];
 struct avd_ctx c[2];
};

static void stop_init(struct stop_fixture *t)
{
 static const struct avd_backend_ops backend={.submit=transport_submit};
 static const struct avd_coded_fmt_ops ops={.run=codec_run};
 static const struct format fmt={.ops=&ops};

 memset(t,0,sizeof(*t));
 t->d.m2m_dev=&core;t->d.backend=&backend;t->d.qfw=&t->qfw;
 for (unsigned int i=0;i<4;i++) {
  t->d.frames[i].idx=i;
  t->d.frames[i].prog=&t->programs[i];
 }
 for (unsigned int i=0;i<2;i++) {
  t->c[i].dev=&t->d;t->c[i].fh.m2m_ctx=&t->m[i];t->c[i].coded_fmt_desc=&fmt;
  t->m[i].ctx=&t->c[i];t->m[i].priv=&t->c[i];
 }
 capacity=4;wake_error=0;send_result=0;prepare_result=0;
}

static void stop_submit(struct stop_fixture *t,unsigned int i,
			struct vb2_v4l2_buffer *src,struct vb2_v4l2_buffer *dst)
{
 t->m[i].src=src;t->m[i].dst=dst;submit(&t->c[i]);
}

/* The codec refuses one damaged picture; the next good one decodes. */
static bool check_refused_picture(void)
{
 struct stop_fixture t;
 struct vb2_v4l2_buffer s[2]={},p[2]={};
 unsigned int sent=send_count;

 stop_init(&t);
 prepare_result=-EINVAL;
 stop_submit(&t,0,&s[0],&p[0]);
 avd_retire(&t.d);
 prepare_result=0;
 assert(p[0].done==1&&p[0].result==VB2_BUF_STATE_ERROR&&send_count==sent);
 stop_submit(&t,0,&s[1],&p[1]);
 if (send_count!=sent+1) {
  puts("FAIL: a refused picture stopped its stream");
  return false;
 }
 complete(&t.d,&t.c[0],0);
 assert(p[1].done==1&&p[1].result==VB2_BUF_STATE_DONE&&!pm_refs);
 puts("PASS: a refused picture does not stop its stream");
 return true;
}

/* As the codecs do: only an intermediate slice depends on nothing. */
static int native_prepare(struct avd_ctx *c,struct avd_frame *f)
{
 if (!prepare_result&&!(c->fh.m2m_ctx->src->flags&V4L2_BUF_FLAG_M2M_HOLD_CAPTURE_BUF))
  f->dep=AVD_DEP_PREV_DONE;
 return prepare_result;
}

static void native_retire(struct avd_ctx *c,struct avd_frame *f,enum vb2_buffer_state state)
{
 (void)c;(void)f;(void)state;
}

/*
 * VP9 has a single bank on this backend, which the retirement of a frame
 * writes. So the first frame of a stream, too, must retire before the next one
 * is prepared, also if it is refused, and whatever the context decoded before.
 */
static bool check_refused_first_frame(void)
{
 static const struct avd_codec_frame_ops frame_ops={.prepare=native_prepare,.retire=native_retire};
 static const struct avd_coded_fmt_ops ops={};
 static const struct format fmt={.frame_ops=&frame_ops,.ops=&ops};
 bool ok=true;

 apple_backend=true;alloc_result=0;
 for (unsigned int slices=0;slices<2;slices++) {
  struct vb2_v4l2_buffer held={.flags=V4L2_BUF_FLAG_M2M_HOLD_CAPTURE_BUF},held_dst={};
  struct vb2_v4l2_buffer s[3]={},p[3]={};
  struct avd_buf fp={.cpu=&fp};
  struct stop_fixture t;
  struct avd_ctx *c=&t.c[0];
  struct vb2_queue output={.type=1,.ctx=c},capture={.type=2,.ctx=c};
  unsigned int sent=send_count;

  stop_init(&t);
  for (unsigned int i=0;i<4;i++) {
   t.programs[i].cpu=&t.programs[i];
   t.d.frame_fp[i]=&fp;
  }
  c->coded_fmt_desc=&fmt;
  open_context(c);
  if (slices) {
   /* An H.264 stream that stops after an intermediate slice. */
   assert(!avd_start_streaming(&output,1)&&avd_queue_ready(c));
   t.m[0].out_q_ctx.q.subsystem_flags=VB2_V4L2_FL_SUPPORTS_M2M_HOLD_CAPTURE_BUF;
   stop_submit(&t,0,&held,&held_dst);
   avd_retire(&t.d);
   assert(held.done==1&&held.result==VB2_BUF_STATE_DONE&&!held_dst.done);
   avd_queue_drain(c);
   avd_m2m_queue_cleanup(&capture,VB2_BUF_STATE_ERROR);
   t.m[0].out_q_ctx.q.subsystem_flags=0;
  }
  assert(!avd_start_streaming(&output,1)&&avd_queue_ready(c));
  prepare_result=-EINVAL;
  stop_submit(&t,0,&s[0],&p[0]);
  prepare_result=0;
  assert(!running&&!p[0].done);
  if (avd_queue_ready(c)) {
   printf("FAIL: a frame is prepared before the refused first one retired%s\n",
          slices?", after H.264 slices":"");
   ok=false;
  }
  avd_retire(&t.d);
  assert(p[0].done==1&&p[0].result==VB2_BUF_STATE_ERROR&&send_count==sent);
  for (unsigned int i=1;i<3;i++) {
   assert(avd_queue_ready(c));
   stop_submit(&t,0,&s[i],&p[i]);
   assert(send_count==sent+i&&!avd_queue_ready(c));
   complete(&t.d,c,0);
   assert(p[i].done==1&&p[i].result==VB2_BUF_STATE_DONE);
  }
  assert(!t.d.inflight&&!pm_refs&&!running);
 }
 apple_backend=false;alloc_result=-ENOMEM;
 if (ok)
  puts("PASS: a refused first frame retires before the next one is prepared");
 return ok;
}

/* One stream hangs the decoder while another one has a picture in flight. */
static bool check_other_stream_timeout(void)
{
 struct stop_fixture t;
 struct vb2_v4l2_buffer s[6]={},p[6]={};
 unsigned int sent;

 stop_init(&t);
 stop_submit(&t,0,&s[0],&p[0]);
 jiffies+=100;
 stop_submit(&t,1,&s[1],&p[1]);
 assert(t.d.inflight==2);
 jiffies=t.d.frames[0].deadline;
 avd_queue_worker(&t.d.queue_work);
 assert(!t.d.inflight&&!pm_refs&&t.d.storm_count==1);
 for (unsigned int i=0;i<2;i++)
  assert(p[i].done==1&&p[i].result==VB2_BUF_STATE_ERROR);

 /* The stream that hung it stays stopped, the other one goes on. */
 sent=send_count;
 stop_submit(&t,0,&s[2],&p[2]);
 assert(t.c[0].broken&&send_count==sent);
 assert(p[2].done==1&&p[2].result==VB2_BUF_STATE_ERROR);
 stop_submit(&t,1,&s[3],&p[3]);
 if (send_count!=sent+1) {
  puts("FAIL: another stream's timeout stopped this stream");
  return false;
 }
 complete(&t.d,&t.c[1],0);
 assert(p[3].done==1&&p[3].result==VB2_BUF_STATE_DONE);

 /* A fatal firmware error that names no picture stops every stream. */
 t.c[0].broken=false;t.c[0].hw_errors=0;
 stop_submit(&t,0,&s[4],&p[4]);
 stop_submit(&t,1,&s[5],&p[5]);
 avd_qfw_fail_all(&t.d,NULL);
 avd_queue_worker(&t.d.queue_work);
 assert(t.c[0].broken&&t.c[1].broken&&!t.d.inflight&&!pm_refs&&!running);
 puts("PASS: a timeout stops only the stream that caused it");
 return true;
}

/* The firmware completes one picture with an I/O error while others are posted. */
static bool check_named_picture(void)
{
 for (unsigned int bad=0;bad<2;bad++) {
  struct stop_fixture t;
  struct vb2_v4l2_buffer s[3]={},p[3]={};
  unsigned int sent;

  stop_init(&t);
  stop_submit(&t,0,&s[0],&p[0]);
  stop_submit(&t,1,&s[1],&p[1]);
  avd_qfw_fail_all(&t.d,&t.d.frames[bad]);
  assert(t.d.qfw->failed);
  avd_queue_worker(&t.d.queue_work);
  assert(!t.d.inflight&&!pm_refs&&t.d.storm_count==1);
  for (unsigned int i=0;i<2;i++)
   assert(p[i].done==1&&p[i].result==VB2_BUF_STATE_ERROR);
  if (!t.c[bad].broken) {
   puts("FAIL: the picture the firmware named didn't stop its stream");
   return false;
  }
  sent=send_count;
  stop_submit(&t,!bad,&s[2],&p[2]);
  if (send_count!=sent+1) {
   puts("FAIL: a picture the firmware named stopped the other stream");
   return false;
  }
  complete(&t.d,&t.c[!bad],0);
  assert(p[2].done==1&&p[2].result==VB2_BUF_STATE_DONE&&!pm_refs);
 }
 puts("PASS: a picture the firmware named stops only its own stream");
 return true;
}

/*
 * The watchdog runs late, when a picture that another stream queued behind the
 * hung one is overdue too.
 */
static bool check_late_watchdog(void)
{
 struct stop_fixture t;
 struct vb2_v4l2_buffer s[3]={},p[3]={};
 unsigned int sent;

 stop_init(&t);
 /* The hung picture isn't in the first slot. */
 stop_submit(&t,1,&s[0],&p[0]);
 stop_submit(&t,0,&s[1],&p[1]);
 t.d.frames[0].deadline+=10;
 jiffies=t.d.frames[0].deadline+20;
 avd_queue_worker(&t.d.queue_work);
 assert(!t.d.inflight&&!pm_refs&&t.d.storm_count==1&&t.c[0].broken);
 sent=send_count;
 stop_submit(&t,1,&s[2],&p[2]);
 if (send_count!=sent+1) {
  puts("FAIL: a late watchdog stopped the stream behind the hung one");
  return false;
 }
 complete(&t.d,&t.c[1],0);
 assert(p[2].done==1&&p[2].result==VB2_BUF_STATE_DONE&&!pm_refs);
 puts("PASS: a late watchdog stops only the stream that hung first");
 return true;
}

static void finish_late(struct avd_frame *f)
{
 assert(avd_slot_complete(f,f->tag,0));
}

/* The hung picture finishes between the watchdog's look and its reset. */
static bool check_late_finish(void)
{
 struct stop_fixture t;
 struct vb2_v4l2_buffer s={},p={};

 stop_init(&t);
 stop_submit(&t,0,&s,&p);
 jiffies=t.d.frames[0].deadline;
 timeout_hook=finish_late;
 avd_queue_worker(&t.d.queue_work);
 timeout_hook=NULL;
 assert(!t.d.inflight&&!pm_refs&&p.done==1&&p.result==VB2_BUF_STATE_ERROR);
 if (!t.c[0].broken) {
  puts("FAIL: a picture that finished during its reset wasn't blamed for it");
  return false;
 }
 puts("PASS: a picture that finishes during its reset is still blamed for it");
 return true;
}

/*
 * One stream hangs the decoder just after another one's picture has finished.
 * That picture waits for the worker, which does the reset first.
 */
static bool check_finished_picture(void)
{
 struct stop_fixture t;
 struct vb2_v4l2_buffer s[7]={},p[7]={};

 stop_init(&t);
 stop_submit(&t,0,&s[0],&p[0]);
 stop_submit(&t,1,&s[1],&p[1]);
 avd_frame_complete(&t.d,t.d.frames[1].tag,0);
 assert(t.d.frames[1].state==AVD_FRAME_DONE&&!p[1].done);
 t.d.frames[0].deadline=jiffies;
 avd_queue_worker(&t.d.queue_work);
 assert(!t.d.inflight&&!pm_refs&&t.d.storm_count==1);
 assert(p[0].done==1&&p[0].result==VB2_BUF_STATE_ERROR&&t.c[0].broken);
 assert(p[1].done==1&&s[1].done==1&&!t.c[1].broken);
 if (p[1].result!=VB2_BUF_STATE_DONE||s[1].result!=VB2_BUF_STATE_DONE) {
  puts("FAIL: a reset failed a picture that was already finished");
  return false;
 }
 /* One that finished with an error still fails. */
 stop_submit(&t,1,&s[2],&p[2]);
 avd_frame_complete(&t.d,t.d.frames[0].tag,-EINVAL);
 avd_reset_queue(&t.d,-ETIMEDOUT);
 avd_retire(&t.d);
 assert(p[2].done==1&&p[2].result==VB2_BUF_STATE_ERROR&&t.c[1].broken);
 /* The next picture of the same stream hangs: only that one fails. */
 stop_init(&t);
 stop_submit(&t,0,&s[3],&p[3]);
 stop_submit(&t,0,&s[4],&p[4]);
 assert(t.d.inflight==2&&t.d.frames[1].state==AVD_FRAME_SUBMITTED);
 avd_frame_complete(&t.d,t.d.frames[0].tag,0);
 t.d.frames[1].deadline=jiffies;
 avd_queue_worker(&t.d.queue_work);
 assert(p[3].done==1&&p[3].result==VB2_BUF_STATE_DONE);
 assert(p[4].done==1&&p[4].result==VB2_BUF_STATE_ERROR&&t.c[0].broken);
 assert(!t.d.inflight&&!pm_refs&&!running);
 /* The older picture hangs with a newer one of its stream finished. */
 stop_init(&t);
 stop_submit(&t,0,&s[5],&p[5]);
 stop_submit(&t,0,&s[6],&p[6]);
 avd_frame_complete(&t.d,t.d.frames[1].tag,0);
 t.d.frames[0].deadline=jiffies;
 avd_queue_worker(&t.d.queue_work);
 assert(p[5].done==1&&p[5].result==VB2_BUF_STATE_ERROR&&t.c[0].broken);
 assert(p[6].done==1&&p[6].result==VB2_BUF_STATE_DONE);
 assert(!t.d.inflight&&!pm_refs&&!running);
 puts("PASS: a reset keeps a picture that was already finished");
 return true;
}

static int session_result;
static int stop_session_start(struct avd_ctx *c) { (void)c;return session_result; }

/* The backend's own failures stop a stream, a busy inbox doesn't. */
static void check_backend_failures(void)
{
 static const struct avd_backend_ops backend={
  .session_start=stop_session_start,.submit=transport_submit
 };
 struct stop_fixture t;
 struct vb2_v4l2_buffer s[2]={},p[2]={};

 stop_init(&t);
 t.d.backend=&backend;
 session_result=-EBUSY;
 stop_submit(&t,0,&s[0],&p[0]);
 avd_queue_worker(&t.d.queue_work);
 assert(!p[0].done&&!t.c[0].broken&&t.d.frames[0].state==AVD_FRAME_RESERVED);
 session_result=0;
 avd_queue_worker(&t.d.queue_work);
 assert(t.d.frames[0].state==AVD_FRAME_SUBMITTED&&t.c[0].session_started);
 complete(&t.d,&t.c[0],0);
 assert(p[0].result==VB2_BUF_STATE_DONE&&!t.c[0].broken);

 session_result=-EIO;
 stop_submit(&t,1,&s[1],&p[1]);
 avd_retire(&t.d);
 assert(p[1].done==1&&p[1].result==VB2_BUF_STATE_ERROR&&t.c[1].broken&&!pm_refs);

 memset(s,0,sizeof(s));memset(p,0,sizeof(p));
 stop_init(&t);
 send_result=-EIO;
 stop_submit(&t,0,&s[0],&p[0]);
 assert(t.c[0].frame_refused&&!p[0].done);
 avd_retire(&t.d);
 send_result=0;
 assert(p[0].done==1&&p[0].result==VB2_BUF_STATE_ERROR&&t.c[0].broken);
 assert(!t.d.inflight&&!pm_refs&&!running);
 puts("PASS: a failed session or submission stops its stream, a busy one doesn't");
}

static struct avd_dev *hook_dev;
static struct avd_ctx *hook_ctx;
static int hook_mode;

static void preparing_race_hook(void)
{
 struct avd_frame *f = &hook_dev->frames[0];
 assert(f->state == AVD_FRAME_PREPARING);
 if (hook_mode == 1) {
  mutex_lock(&hook_dev->queue_mutex);
  avd_reset_queue(hook_dev, -ETIMEDOUT);
  avd_retire(hook_dev);
  assert(f->state == AVD_FRAME_PREPARING && f->status == -ETIMEDOUT);
  mutex_unlock(&hook_dev->queue_mutex);
 } else if (hook_mode == 2) {
  mutex_lock(&hook_dev->queue_mutex);
  WRITE_ONCE(hook_ctx->draining, true);
  avd_retire(hook_dev);
  assert(f->state == AVD_FRAME_PREPARING);
  mutex_unlock(&hook_dev->queue_mutex);
 } else if (hook_mode == 3) {
  mutex_lock(&hook_dev->queue_mutex);
  WRITE_ONCE(hook_dev->stopping, true);
  avd_reset_queue(hook_dev, -ESHUTDOWN);
  avd_retire(hook_dev);
  assert(f->state == AVD_FRAME_PREPARING && f->status == -ESHUTDOWN);
  mutex_unlock(&hook_dev->queue_mutex);
 }
}

static void check_dst_fence_atomic_and_races(void)
{
 static const struct avd_backend_ops backend = { .submit = transport_submit };
 static const struct avd_coded_fmt_ops ops = { .run = codec_run };
 static const struct format fmt = { .ops = &ops };
 struct device dev = {};
 struct dma_resv r0 = {}, r1 = {}, r_shared = {};
 struct dma_buf b0 = { .resv = &r0, .refcount = 1 };
 struct dma_buf b1 = { .resv = &r1, .refcount = 1 };
 struct dma_buf bs0 = { .resv = &r_shared, .refcount = 1 };
 struct dma_buf bs1 = { .resv = &r_shared, .refcount = 1 };
 struct dma_buf *collected[VIDEO_MAX_PLANES];
 struct vb2_v4l2_buffer dst = {};
 struct avd_frame frame = { .dst = &dst };
 unsigned int sig_before = signalling_calls;

 /* Deduplication by dma_resv pointer prevents ww_mutex -EALREADY. */
 dst.vb2_buf.num_planes = 2;
 dst.vb2_buf.planes[0].dbuf = &bs0;
 dst.vb2_buf.planes[1].dbuf = &bs1;
 assert(avd_frame_collect_dst_dbufs(&frame, collected) == 1);
 assert(collected[0] == &bs0 && bs0.refcount == 2 && bs1.refcount == 1);
 dma_buf_put(collected[0]);
 assert(bs0.refcount == 1);

 /* Reserve failure on plane 1 publishes zero fences on either plane. */
 dst.vb2_buf.planes[0].dbuf = &b0;
 dst.vb2_buf.planes[1].dbuf = &b1;
 assert(avd_frame_collect_dst_dbufs(&frame, collected) == 2);
 r1.fail_reserve = true;
 assert(!avd_create_dst_fence(&dev, collected, 2, 1, 1));
 assert(!r0.fences_added && !r1.fences_added && !r0.locked && !r1.locked && !live_fences);
 r1.fail_reserve = false;

 /* -EDEADLK on plane 1 unwinds plane 0, slow-locks plane 1, and publishes atomically. */
 r1.force_deadlk_once = 1;
 frame.dst_fence = avd_create_dst_fence(&dev, collected, 2, 1, 2);
 assert(frame.dst_fence && r0.fences_added == 1 && r1.fences_added == 1);
 assert(!r0.locked && !r1.locked && r0.last_fence == frame.dst_fence && r1.last_fence == frame.dst_fence);
 avd_frame_signal_dst_fence(&frame, -EIO);
 assert(!frame.dst_fence && r0.last_fence->signaled && r0.last_fence->error == -EIO);
 assert(signalling_calls > sig_before);
 dma_fence_put(r0.last_fence); r0.last_fence = NULL;
 dma_fence_put(r1.last_fence); r1.last_fence = NULL;
 assert(!live_fences);
 dma_buf_put(collected[0]);
 dma_buf_put(collected[1]);
 assert(b0.refcount == 1 && b1.refcount == 1);

 /* Concurrent reset, drain, and stop during AVD_FRAME_PREPARING cancel cleanly. */
 for (int mode = 1; mode <= 3; mode++) {
  struct avd_dev d = { .dev = &dev, .m2m_dev = &core, .backend = &backend };
  struct fake_m2m m = {};
  struct avd_ctx c = { .dev = &d, .fh.m2m_ctx = &m, .coded_fmt_desc = &fmt, .fence_context = 7 };
  struct avd_buf prog = {};
  struct vb2_v4l2_buffer s = {}, p_dst = {};
  unsigned int sent_before = send_count;

  d.frames[0].idx = 0; d.frames[0].prog = &prog;
  d.contexts = &c; m.ctx = &c; m.priv = &c;
  p_dst.vb2_buf.num_planes = 1;
  p_dst.vb2_buf.planes[0].dbuf = &b0;
  m.src = &s; m.dst = &p_dst;
  capacity = 2; wake_error = 0; prepare_result = 0; send_result = 0;
  hook_dev = &d; hook_ctx = &c; hook_mode = mode;
  on_resv_lock_hook = preparing_race_hook;

  submit(&c);
  assert(!on_resv_lock_hook);
  assert(send_count == sent_before && !running);
  /* The next frame can be built before this one retires. */
  assert(c.frame_refused);
  if (mode == 3) {
   assert(!d.inflight && !pm_refs && s.done == 1 && p_dst.done == 1);
  } else {
   assert(d.inflight == 1 && d.frames[0].state == AVD_FRAME_DONE && d.frames[0].dst_fence);
   avd_retire(&d);
   assert(!d.inflight && !pm_refs && s.done == 1 && p_dst.done == 1);
  }
  assert(s.result == VB2_BUF_STATE_ERROR && p_dst.result == VB2_BUF_STATE_ERROR);
  assert(r0.last_fence && r0.last_fence->signaled);
  if (mode == 1) assert(r0.last_fence->error == -ETIMEDOUT);
  else if (mode == 2) assert(r0.last_fence->error == -ECANCELED);
  else assert(r0.last_fence->error == -ESHUTDOWN);
  dma_fence_put(r0.last_fence); r0.last_fence = NULL;
  assert(!live_fences && b0.refcount == 1);
 }
 puts("PASS: dst_fence ww_ctx unwind, atomic reserve-before-publish, and PREPARING cancel races");
}

struct abba_ctx {
 struct avd_dev *d;
 struct avd_ctx *c;
 struct dma_resv *resv;
 struct dma_fence *wait_fence;
 pthread_mutex_t sync_lock;
 pthread_cond_t sync_cond;
 bool importer_locked;
};

static void *abba_importer_thread(void *arg)
{
 struct abba_ctx *a = arg;

 assert(!dma_resv_lock(a->resv, NULL));
 pthread_mutex_lock(&a->sync_lock);
 a->importer_locked = true;
 pthread_cond_broadcast(&a->sync_cond);
 pthread_mutex_unlock(&a->sync_lock);

 dma_fence_wait_host(a->wait_fence);
 dma_resv_unlock(a->resv);
 return NULL;
}

static void *abba_submit_thread(void *arg)
{
 struct abba_ctx *a = arg;

 avd_queue_submit_work(&a->c->submit_work);
 return NULL;
}

static void check_dst_fence_abba_threads(void)
{
 static const struct avd_backend_ops backend = { .submit = transport_submit };
 static const struct avd_coded_fmt_ops ops = { .run = codec_run };
 static const struct format fmt = { .ops = &ops };
 struct device dev = {};
 struct avd_dev d = { .dev = &dev, .m2m_dev = &core, .backend = &backend };
 struct avd_buf programs[2] = {};
 struct fake_m2m m[2] = {};
 struct avd_ctx c[2] = {};
 struct vb2_v4l2_buffer s[2] = {}, dst[2] = {};
 struct dma_resv resv = {};
 struct dma_buf dbuf = { .resv = &resv, .refcount = 1 };
 struct abba_ctx abba = {
  .d = &d, .c = &c[1], .resv = &resv,
  .sync_lock = PTHREAD_MUTEX_INITIALIZER,
  .sync_cond = PTHREAD_COND_INITIALIZER,
 };
 pthread_t t_imp, t_sub;

 for (unsigned int i = 0; i < 2; i++) {
  d.frames[i].idx = i; d.frames[i].prog = &programs[i];
  c[i].dev = &d; c[i].fh.m2m_ctx = &m[i]; c[i].coded_fmt_desc = &fmt;
  c[i].fence_context = i + 10;
  m[i].ctx = &c[i]; m[i].priv = &c[i];
  dst[i].vb2_buf.num_planes = 1;
  dst[i].vb2_buf.planes[0].dbuf = &dbuf;
 }
 capacity = 2; prepare_result = 0; send_result = 0;

 /* Frame 0 attaches fence0 and stays in flight. */
 m[0].src = &s[0]; m[0].dst = &dst[0];
 submit(&c[0]);
 assert(d.frames[0].state == AVD_FRAME_SUBMITTED && d.frames[0].dst_fence);
 abba.wait_fence = dma_fence_get(d.frames[0].dst_fence);

 /* Importer holds dma_resv_lock while waiting for Frame 0's dst_fence. */
 assert(!pthread_create(&t_imp, NULL, abba_importer_thread, &abba));
 pthread_mutex_lock(&abba.sync_lock);
 while (!abba.importer_locked)
  pthread_cond_wait(&abba.sync_cond, &abba.sync_lock);
 pthread_mutex_unlock(&abba.sync_lock);

 /* Frame 1 submits concurrently on the same dma_buf; must drop queue_mutex. */
 m[1].src = &s[1]; m[1].dst = &dst[1];
 assert(!running);
 running = &c[1];
 core.curr_ctx = &m[1];
 assert(!pthread_create(&t_sub, NULL, abba_submit_thread, &abba));

 /* Wait until submit_work enters AVD_FRAME_PREPARING outside queue_mutex. */
 while (READ_ONCE(d.frames[1].state) != AVD_FRAME_PREPARING)
  usleep(100);

 /* Retire Frame 0 under queue_mutex: unblocks importer without AB-BA deadlock. */
 mutex_lock(&d.queue_mutex);
 d.frames[0].state = AVD_FRAME_DONE;
 avd_retire(&d);
 mutex_unlock(&d.queue_mutex);

 assert(!pthread_join(t_imp, NULL));
 assert(!pthread_join(t_sub, NULL));
 assert(!running && d.frames[1].state == AVD_FRAME_SUBMITTED && d.frames[1].dst_fence);
 assert(abba.wait_fence->signaled);
 dma_fence_put(abba.wait_fence);

 /* Retire Frame 1 and verify zero leaked fences or dma_buf refs. */
 mutex_lock(&d.queue_mutex);
 d.frames[1].state = AVD_FRAME_DONE;
 avd_retire(&d);
 mutex_unlock(&d.queue_mutex);
 assert(resv.last_fence && resv.last_fence->signaled);
 dma_fence_put(resv.last_fence); resv.last_fence = NULL;
 assert(!live_fences && dbuf.refcount == 1 && !d.inflight && !pm_refs);
 puts("PASS: 2-thread dma_resv_lock -> dma_fence_wait vs submit_work has no AB-BA deadlock");
}

int main(void) {
 static const struct avd_backend_ops backend={.submit=transport_submit};
 struct avd_dev d={.m2m_dev=&core,.backend=&backend};struct avd_buf programs[16]={};
 static const struct avd_coded_fmt_ops ops={.run=codec_run};
 static const struct format fmt={.ops=&ops,.fourcc=V4L2_PIX_FMT_H264_SLICE};
 struct fake_m2m m[2]={};struct avd_ctx c[2]={};
 struct vb2_v4l2_buffer src[24]={},dst[24]={};
 for(unsigned int i=0;i<16;i++){d.frames[i].idx=i;d.frames[i].prog=&programs[i];}
 for(unsigned int i=0;i<2;i++){c[i].dev=&d;c[i].fh.m2m_ctx=&m[i];c[i].coded_fmt_desc=&fmt;m[i].ctx=&c[i];m[i].priv=&c[i];}
 /* Non-HOLD jobs detach once, finish dispatch once, retire buffers later. */
 m[0].src=&src[0];m[0].dst=&dst[0];submit(&c[0]);assert(!running&&d.inflight==1&&finishes==1);
 assert(!src[0].done&&!dst[0].done);
 /* The next context keeps the running dispatch while capacity is full. */
 m[1].src=&src[1];m[1].dst=&dst[1];submit(&c[1]);
 assert(running==&c[1]&&d.deferred_ctx==&c[1]&&finishes==1);
 complete(&d,&c[0],0);assert(src[0].done&&dst[0].done&&!d.inflight);
 d.deferred_ctx=NULL;avd_queue_submit_work(&c[1].submit_work);
 assert(!running&&finishes==2);complete(&d,&c[1],0);assert(finishes==2);
 /* Final slices release dispatch early without returning either DMA buffer. */
 m[0].out_q_ctx.q.subsystem_flags=VB2_V4L2_FL_SUPPORTS_M2M_HOLD_CAPTURE_BUF;
 m[0].src=&src[2];m[0].dst=&dst[2];submit(&c[0]);
 assert(!running&&finishes==3&&!owned(&d,&c[0])->scheduler_held);
 assert(!m[0].src&&!m[0].dst&&!src[2].done&&!dst[2].done);
 complete(&d,&c[0],0);assert(finishes==3&&!raw_finishes);
 /* A held intermediate slice returns only OUTPUT and keeps CAPTURE. */
 src[3].flags=V4L2_BUF_FLAG_M2M_HOLD_CAPTURE_BUF;
 m[0].src=&src[3];m[0].dst=&dst[3];submit(&c[0]);
 avd_retire(&d);
 assert(!d.inflight&&!running&&src[3].done&&!dst[3].done&&dst[3].is_held);
 src[13].flags=V4L2_BUF_FLAG_M2M_HOLD_CAPTURE_BUF;m[0].src=&src[13];submit(&c[0]);
 avd_retire(&d);
 assert(!d.inflight&&!running&&src[13].done&&!dst[3].done&&dst[3].is_held);
 m[0].src=&src[4];submit(&c[0]);
 assert(!running&&!src[4].done&&!dst[3].done&&!dst[3].is_held);
 complete(&d,&c[0],0);assert(src[4].done&&dst[3].done);
 /* Final-slice prepare failures detach early and retire buffers with error. */
 dst[5].vb2_buf.h264_intra=true;assert(!c[0].frame_refused);
 prepare_result=-EINVAL;m[0].src=&src[5];m[0].dst=&dst[5];submit(&c[0]);
 /* The codec learns of it with the next frame, which can come before retirement. */
 assert(c[0].frame_refused&&!c[1].frame_refused);c[0].frame_refused=false;
 assert(!running&&!src[5].done&&!dst[5].done);avd_retire(&d);
 assert(src[5].done&&dst[5].done&&!dst[5].vb2_buf.h264_intra);
 c[0].broken=false;prepare_result=0;
 /* A rejected intermediate slice retains CAPTURE until its final/error slice. */
 struct vb2_v4l2_buffer rejected={.flags=V4L2_BUF_FLAG_M2M_HOLD_CAPTURE_BUF},
  rejected_dst={},rejected_last={};
 prepare_result=-EINVAL;m[0].src=&rejected;m[0].dst=&rejected_dst;submit(&c[0]);
 assert(running==&c[0]&&!rejected.done&&!rejected_dst.done);avd_retire(&d);
 assert(!running&&rejected.done&&!rejected_dst.done&&rejected_dst.is_held&&!d.inflight);
 m[0].src=&rejected_last;submit(&c[0]);avd_retire(&d);
 assert(!running&&rejected_last.done&&rejected_dst.done&&!d.inflight);
 assert(rejected_dst.result==VB2_BUF_STATE_ERROR);
 c[0].broken=false;prepare_result=0;
 /* PM failure and stopped-stream dispatch finish the current job once and complete request controls. */
 {
  int req_pm = 0, req_drain = 0;
  unsigned int reqs_before = req_completes;

  src[6].vb2_buf.req_obj.req = &req_pm;
  pm_error=-EIO;m[0].src=&src[6];m[0].dst=&dst[6];submit(&c[0]);
  assert(!running&&!d.inflight&&req_completes==reqs_before+1&&last_req==&req_pm&&last_req_hdl==&c[0].ctrl_hdl);
  src[7].vb2_buf.req_obj.req = &req_drain;
  pm_error=0;c[0].draining=true;m[0].src=&src[7];m[0].dst=&dst[7];submit(&c[0]);
  assert(!running&&src[7].done&&dst[7].done&&!d.inflight&&!pm_refs);
  assert(req_completes==reqs_before+2&&last_req==&req_drain&&last_req_hdl==&c[0].ctrl_hdl);
 }
 /* The native prepare failure path detaches and finishes a non-HOLD job. */
 static const struct avd_codec_frame_ops native_ops={.prepare=codec_prepare};
 static const struct format native_fmt={.frame_ops=&native_ops};
 c[1].coded_fmt_desc=&native_fmt;prepare_result=-EINVAL;
 programs[0].cpu=&programs[0];m[1].src=&src[8];m[1].dst=&dst[8];
 submit(&c[1]);assert(!running);avd_retire(&d);
 assert(src[8].done&&dst[8].done&&!d.inflight&&!pm_refs);
 /* The next picture really prepares while the first still owns DMA buffers. */
 c[0].draining=false;c[0].broken=false;prepare_result=0;capacity=2;
 m[0].src=&src[9];m[0].dst=&dst[9];submit(&c[0]);
 m[0].src=&src[10];m[0].dst=&dst[10];submit(&c[0]);
 assert(d.inflight==2&&!running&&!src[9].done&&!dst[9].done&&!src[10].done&&!dst[10].done);
 complete(&d,&c[0],0);assert(src[9].done&&dst[9].done&&!src[10].done&&!dst[10].done);
 complete(&d,&c[0],0);assert(src[10].done&&dst[10].done&&!d.inflight&&!pm_refs&&!raw_finishes);
 /* The first slice of the next picture cannot pass the previous final slice. */
 {
  struct vb2_v4l2_buffer previous_src={},previous_dst={},next_dst={};
  struct vb2_v4l2_buffer next_src={.flags=V4L2_BUF_FLAG_M2M_HOLD_CAPTURE_BUF},last_src={};
  unsigned int sent_before=send_count;

  m[0].src=&previous_src;m[0].dst=&previous_dst;submit(&c[0]);
  struct avd_frame *previous=owned(&d,&c[0]);assert(previous);
  m[0].src=&next_src;m[0].dst=&next_dst;submit(&c[0]);
  avd_retire(&d);
  assert(!next_src.done);
  assert(running==&c[0]&&d.inflight==2&&send_count==sent_before+1);
  assert(!previous_src.done&&!previous_dst.done&&!next_src.done&&!next_dst.done);
  previous->state=AVD_FRAME_DONE;avd_retire(&d);
  assert(previous_src.done&&previous_dst.done&&next_src.done&&!next_dst.done);
  assert(next_dst.is_held&&!running&&!d.inflight&&!pm_refs);
  m[0].src=&last_src;submit(&c[0]);complete(&d,&c[0],0);
  assert(last_src.done&&next_dst.done&&!d.inflight&&!pm_refs);
  puts("PASS: held OUTPUT waits for the previous picture in the same stream");
 }
 /* The inbox opens after an earlier picture fails in the same stream. */
 struct vb2_v4l2_buffer isrc = {}, idst = {}, bsrc = {}, bdst = {};
 m[0].src = &isrc; m[0].dst = &idst; submit(&c[0]);
 send_result = -EBUSY;
 m[0].src = &bsrc; m[0].dst = &bdst; submit(&c[0]);
 assert(d.frames[1].state == AVD_FRAME_RESERVED && pm_refs == 2);
 assert(avd_slot_complete(&d.frames[0], d.frames[0].tag, -EINVAL));
 unsigned int before_retry = send_count;
 send_result = 0;
 avd_queue_worker(&d.queue_work);
 assert(c[0].broken && send_count == before_retry && !d.inflight && !pm_refs);
 assert(d.frames[1].state == AVD_FRAME_FREE && d.frames[1].status == -ECANCELED);
 assert(isrc.done && idst.done && bsrc.done && bdst.done);
 assert(bsrc.result == VB2_BUF_STATE_ERROR && bdst.result == VB2_BUF_STATE_ERROR);
 c[0].broken = false;
 puts("PASS: broken stream retires its reserved picture without another submit");
 /* Each probed multislice picture submits exactly once after its last slice. */
 const unsigned int pictures[] = {1,3,4,9,10,12,20};
 for(unsigned int p=0;p<sizeof(pictures)/sizeof(pictures[0]);p++) {
  struct vb2_v4l2_buffer picture_src[20]={},picture_dst={};
  unsigned int sent_before=send_count;
  m[0].dst=&picture_dst;
  for(unsigned int slice=0;slice<pictures[p];slice++) {
   bool last=slice+1==pictures[p];
   picture_src[slice].flags=last?0:V4L2_BUF_FLAG_M2M_HOLD_CAPTURE_BUF;
   m[0].src=&picture_src[slice];submit(&c[0]);
   avd_retire(&d);
   assert(!running&&!picture_dst.done);
   if(!last) assert(picture_src[slice].done&&picture_dst.is_held&&send_count==sent_before);
   else assert(!picture_src[slice].done&&!picture_dst.is_held&&send_count==sent_before+1);
  }
  complete(&d,&c[0],0);
  assert(picture_dst.done&&!d.inflight&&!pm_refs);
 }
 unsigned int before=finishes;
 avd_queue_submit_work(&c[0].submit_work);assert(finishes==before&&!d.inflight);
 capacity=1;c[1].coded_fmt_desc=&fmt;c[1].broken=false;
 m[0].src=&src[11];m[0].dst=&dst[11];submit(&c[0]);
 m[1].src=&src[12];m[1].dst=&dst[12];submit(&c[1]);
 assert(running==&c[1]&&d.deferred_ctx==&c[1]);before=finishes;
 avd_queue_submit_work(&c[0].submit_work);
 assert(running==&c[1]&&d.deferred_ctx==&c[1]&&finishes==before);
 complete(&d,&c[0],0);avd_queue_submit_work(&c[1].submit_work);complete(&d,&c[1],0);
 assert(!running&&!d.inflight&&!pm_refs&&!raw_finishes);
 /* A drain ends a deferred job, whose frame is lost. The codec may go on after it. */
 {
  struct vb2_v4l2_buffer drain_src[2]={},drain_dst[2]={};
  c[1].frame_refused=false;
  m[0].src=&drain_src[0];m[0].dst=&drain_dst[0];submit(&c[0]);
  m[1].src=&drain_src[1];m[1].dst=&drain_dst[1];submit(&c[1]);
  assert(d.deferred_ctx==&c[1]&&!c[1].frame_refused);
  avd_queue_drain(&c[1]);
  assert(c[1].frame_refused&&!d.deferred_ctx&&!running&&d.inflight==1);
  assert(drain_src[1].result==VB2_BUF_STATE_ERROR&&drain_dst[1].result==VB2_BUF_STATE_ERROR);
  c[1].draining=false;c[1].frame_refused=false;
  complete(&d,&c[0],0);assert(!running&&!d.inflight&&!pm_refs);
 }
 /* Inbox pressure cannot reverse two pictures of a context. */
 capacity=3;send_result=-EBUSY;unsigned int sent=send_count;
 m[0].src=&src[14];m[0].dst=&dst[14];submit(&c[0]);
 u32 first=d.frames[0].tag;
 assert(d.frames[0].state==AVD_FRAME_RESERVED&&send_count==sent);
 send_result=0;m[0].src=&src[15];m[0].dst=&dst[15];submit(&c[0]);
 u32 second=d.frames[1].tag;
 assert(d.frames[1].state==AVD_FRAME_RESERVED&&send_count==sent);
 m[1].src=&src[16];m[1].dst=&dst[16];submit(&c[1]);
 assert(d.frames[2].state==AVD_FRAME_SUBMITTED&&send_count==sent+1);
 assert(!avd_send_frame(&d,&d.frames[0]));assert(!avd_send_frame(&d,&d.frames[1]));
 assert(send_tags[sent+1]==first&&send_tags[sent+2]==second);
 complete(&d,&c[1],0);complete(&d,&c[0],0);complete(&d,&c[0],0);
 assert(!running&&!d.inflight&&!pm_refs&&!raw_finishes);
 /* Rest rejects new frames without taking PM refs or waking hardware. */
 d.rest_until=jiffies+100;unsigned int old_wakes=wakes;c[0].frame_refused=false;
 m[0].src=&src[17];m[0].dst=&dst[17];submit(&c[0]);
 assert(!running&&!d.inflight&&!pm_refs&&wakes==old_wakes&&src[17].done&&dst[17].done);
 assert(c[0].frame_refused);c[0].frame_refused=false;
 jiffies=d.rest_until;d.storm_count=3;c[0].broken=false;
 m[0].src=&src[18];m[0].dst=&dst[18];submit(&c[0]);
 assert(!running&&wakes==old_wakes+1&&irq_enables==1&&!d.rest_until&&!d.storm_count);
 complete(&d,&c[0],0);assert(!pm_refs&&!c[0].frame_refused);
 /* A rest for a power cycle, within the budget, leaves the budget spent. */
 d.rest_until=jiffies;d.storm_count=2;src[18].done=dst[18].done=false;
 m[0].src=&src[18];m[0].dst=&dst[18];submit(&c[0]);
 assert(!running&&wakes==old_wakes+2&&irq_enables==2&&!d.rest_until&&d.storm_count==2);
 d.storm_count=0;irq_enables=1;
 complete(&d,&c[0],0);assert(!pm_refs&&!c[0].frame_refused);
 /* Not powered off when a storm's rest ends: rest again, do not retire. */
 {
  int req_again=0;
  struct vb2_v4l2_buffer again_src[3]={{.vb2_buf.req_obj.req=&req_again}},again_dst[3]={};
  unsigned int reqs_before=req_completes,old_sent=send_count;

  old_wakes=wakes;
  d.rest_until=jiffies;d.storm_count=3;wake_error=-EAGAIN;
  m[0].src=&again_src[0];m[0].dst=&again_dst[0];submit(&c[0]);
  assert(!d.faulted&&d.rest_until==jiffies+AVD_POWER_CYCLE_REST&&d.storm_count==3);
  assert(wakes==old_wakes+1&&irq_enables==1&&send_count==old_sent&&c[0].frame_refused);
  avd_retire(&d);assert(!running&&!d.inflight&&!pm_refs&&!c[0].broken);
  assert(again_src[0].result==VB2_BUF_STATE_ERROR&&again_dst[0].result==VB2_BUF_STATE_ERROR);
  assert(req_completes==reqs_before+1&&last_req==&req_again);
  /* The new rest holds no PM reference, so the decoder can power off. */
  m[0].src=&again_src[1];m[0].dst=&again_dst[1];submit(&c[0]);
  assert(!running&&!pm_refs&&wakes==old_wakes+1&&again_src[1].done);
  jiffies=d.rest_until;wake_error=0;c[0].frame_refused=false;
  m[0].src=&again_src[2];m[0].dst=&again_dst[2];submit(&c[0]);
  assert(wakes==old_wakes+2&&irq_enables==2&&!d.rest_until&&!d.storm_count);
  assert(send_count==old_sent+1&&!c[0].frame_refused);
  irq_enables=1;
  complete(&d,&c[0],0);assert(!pm_refs&&again_dst[2].result==VB2_BUF_STATE_DONE);
 }
 /* Perf floor hooks stay silent without perf_ops and track streams when enabled. */
 assert(!perf_starts&&perf_idles);
 {
  static const int fake_perf_ops;
  struct vb2_v4l2_buffer perf_src[3]={},perf_dst[3]={};
  unsigned int old_idles=perf_idles;
  d.pm.perf_ops=&fake_perf_ops;
  c[0].width=3840;c[0].height=2160;c[1].width=1920;c[1].height=1080;
  m[0].src=&perf_src[0];m[0].dst=&perf_dst[0];submit(&c[0]);
  assert(perf_starts==1&&last_perf_width==3840&&last_perf_height==2160);
  assert(last_perf_inflight==1&&perf_idles==old_idles);
  m[1].src=&perf_src[1];m[1].dst=&perf_dst[1];submit(&c[1]);
  assert(perf_starts==2&&last_perf_width==1920&&last_perf_height==1080);
  assert(last_perf_inflight==2&&perf_idles==old_idles);
  complete(&d,&c[0],0);assert(perf_idles==old_idles);
  complete(&d,&c[1],0);assert(perf_idles==old_idles+1&&!d.inflight&&!pm_refs);
  perf_src[2].flags=V4L2_BUF_FLAG_M2M_HOLD_CAPTURE_BUF;
  m[0].src=&perf_src[2];m[0].dst=&perf_dst[2];submit(&c[0]);
  avd_retire(&d);
  assert(perf_starts==2&&perf_idles==old_idles+2&&!d.inflight&&!pm_refs);
  m[0].dst=NULL;
  d.pm.perf_ops=NULL;
 }
 /* A failed wake retires the decoder, completes request controls once, and never posts a frame. */
 {
  int req_wake = 0, req_wake_native = 0;
  struct vb2_v4l2_buffer native_wake_src = { .vb2_buf.req_obj.req = &req_wake_native }, native_wake_dst = {};
  unsigned int reqs_before = req_completes;
  unsigned int old_sent=send_count;

  src[19].vb2_buf.req_obj.req = &req_wake;
  d.rest_until=jiffies;wake_error=-EIO;m[0].src=&src[19];m[0].dst=&dst[19];
  submit(&c[0]);assert(d.faulted&&irq_enables==1&&send_count==old_sent);
  avd_retire(&d);assert(!running&&!pm_refs&&src[19].done&&dst[19].done);
  assert(req_completes==reqs_before+1&&last_req==&req_wake&&last_req_hdl==&c[0].ctrl_hdl);

  /* Native frame_ops codec completes request controls once in avd_retire(), not twice. */
  d.faulted=false;d.rest_until=jiffies;c[1].coded_fmt_desc=&native_fmt;c[1].broken=false;
  m[1].src=&native_wake_src;m[1].dst=&native_wake_dst;
  submit(&c[1]);assert(d.faulted&&irq_enables==1&&send_count==old_sent);
  avd_retire(&d);assert(!running&&!pm_refs&&native_wake_src.done&&native_wake_dst.done);
  assert(req_completes==reqs_before+2&&last_req==&req_wake_native&&last_req_hdl==&c[1].ctrl_hdl);
 }
 if (!(check_refused_picture()&check_refused_first_frame()&check_other_stream_timeout()&
       check_named_picture()&check_late_watchdog()&
       check_late_finish()))
  exit(1);
 check_backend_failures();
 check_held_reset();
 if (!check_finished_picture())
  exit(1);
 check_dst_fence_atomic_and_races();
 check_dst_fence_abba_threads();
 puts("PASS: production dispatch/retire: rest/wake, final/held slices, two contexts, capacity retry, prepare/PM/abort errors, exactly-once job_finish");
}
'''

VP_MAIN = r'''
static unsigned int vp_calls;
static bool dependency_ready;
static bool fake_ready(struct avd_ctx *c) { (void)c;return dependency_ready; }
static void vp_callback(struct avd_ctx *c,struct vb2_v4l2_buffer *dst) {
 (void)c;assert(dst&&!dst->done);vp_calls++;dependency_ready=true;
}
static void check_vp_events(void) {
 struct avd_dev d={};struct avd_ctx c={.dev=&d,.next_dep=AVD_DEP_PREV_DONE,.max_frames=2};
 struct vb2_v4l2_buffer dst={};
 const struct avd_coded_fmt_ops ops={.ready=fake_ready,.vp_done=vp_callback};
 const struct format fmt={.ops=&ops};c.coded_fmt_desc=&fmt;
 struct avd_frame *f=&d.frames[0];f->idx=0;
 assert(!avd_slot_reserve(f,&c,1));f->state=AVD_FRAME_SUBMITTED;f->dst=&dst;
 assert(!avd_queue_ready(&c));
 avd_frame_vp_complete(&d,0x10010);assert(!f->vp_done&&!vp_calls);
 avd_frame_vp_complete(&d,0x10);assert(f->vp_done&&!vp_calls&&!f->vp_retired);
 assert(!avd_queue_ready(&c));avd_retire_vp(&d);
 assert(vp_calls==1&&f->vp_retired&&avd_queue_ready(&c));
 assert(f->state==AVD_FRAME_SUBMITTED&&f->dst==&dst&&!dst.done);
 avd_frame_vp_complete(&d,0x10);avd_retire_vp(&d);assert(vp_calls==1);
 f->state=AVD_FRAME_FREE;assert(!avd_slot_reserve(f,&c,2));assert(!f->vp_done&&!f->vp_retired);
 f->state=AVD_FRAME_SUBMITTED;avd_frame_vp_complete(&d,0x10);assert(!f->vp_done);
 avd_frame_vp_complete(&d,0x20);f->status=-EIO;f->state=AVD_FRAME_DONE;
 avd_retire_vp(&d);assert(vp_calls==1&&f->vp_retired);
 puts("PASS: production VP event: stale/duplicate/reset tags, callback dependency and retained PP ownership");
}
'''


QUEUE_PRELUDE = r'''

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <linux/videodev2.h>
#define VB2_MMAP 1
#define VB2_DMABUF 2
#define VB2_MAX_FRAME 32
#define VB2_V4L2_FL_SUPPORTS_M2M_HOLD_CAPTURE_BUF 1
#define max(a, b) ((a) > (b) ? (a) : (b))
struct vb2_queue {
 unsigned int type, io_modes, dma_attrs, buf_struct_size, timestamp_flags;
 unsigned int subsystem_flags, max_num_buffers;
 void *drv_priv, *lock, *dev;
 const void *ops, *mem_ops;
 bool supports_requests, allow_cache_hints, bidirectional;
};
struct avd_dev { int vdev_lock; void *dev; struct { void *dev; } v4l2_dev; };
struct avd_coded_fmt_desc { unsigned int subsystem_flags; };
struct avd_ctx { struct avd_dev *dev; const struct avd_coded_fmt_desc *coded_fmt_desc; };
struct v4l2_m2m_buffer { int unused; };
struct avd_decoded_buffer { int unused; };
static const int avd_queue_ops, vb2_dma_contig_memops;
static unsigned int flags_at_init;
static int vb2_queue_init(struct vb2_queue *q)
{
 if (q->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)
  flags_at_init = q->subsystem_flags;
 return 0;
}

'''
QUEUE_MAIN = r'''

int main(void)
{
 const struct avd_coded_fmt_desc h264 = { 1 }, vp9 = { 0 };
 struct avd_dev dev = {0};
 struct avd_ctx ctx = { .dev = &dev, .coded_fmt_desc = &h264 };
 struct vb2_queue src = {0}, dst = {0};
 if (avd_m2m_queue_init(&ctx, &src, &dst)) return 1;
 /* CREATE_BUFS count=0 returns these capabilities. FFmpeg caches them. */
 unsigned int cached_hold = src.subsystem_flags & 1;
 select_features(&src, &h264);
 assert(flags_at_init == 1 && cached_hold == 1);
 select_features(&src, &vp9);
 assert(src.subsystem_flags == 0);
 select_features(&src, &h264);
 assert(src.subsystem_flags == 1);
 assert(flags_at_init == 1 && cached_hold == 1 && src.subsystem_flags == 1);
 puts("PASS: CREATE_BUFS before S_FMT exposes HOLD; format switches clear stale flags");
 return 0;
}

'''

def queue_capabilities(out):
    source = (ROOT / 'avd-v4l2.c').read_text()
    assignment = re.search(r'vq->subsystem_flags\s*\|?=\s*desc->subsystem_flags;', source)[0]
    code = QUEUE_PRELUDE + function((ROOT / 'avd-drv.c').read_text(), 'avd_m2m_queue_init')
    code += '\nstatic void select_features(struct vb2_queue *vq, const struct avd_coded_fmt_desc *desc) {\n'
    code += assignment + '\n}\n' + QUEUE_MAIN
    dest = out / 'queue-capabilities.c'
    dest.write_text(code)
    exe = dest.with_suffix('')
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-g', str(dest), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)


def main():
    out = Path(sys.argv[1]).resolve()
    out.mkdir(parents=True, exist_ok=True)
    queue_capabilities(out)
    names = ['avd-backend-queue.c', 'avd-drv.c', 'avd-queue.c', 'avd-queue-internal.h', 'avd-queue.h',
             'avd-v4l2.c']
    (out / 'core.sha256').write_text(hashlib.sha256(CORE.read_bytes()).hexdigest()+'  v4l2-mem2mem.c\n')
    (out / 'inputs.sha256').write_text(''.join(hashlib.sha256((ROOT / n).read_bytes()).hexdigest()+'  '+n+'\n' for n in names))
    qh = (ROOT / 'avd-queue.h').read_text()
    # What a context starts with, straight from avd_open().
    opened = re.search(r'\tctx->next_dep = \w+;\n', function((ROOT / 'avd-drv.c').read_text(), 'avd_open'))
    frame = qh[qh.index('enum avd_frame_state'):qh.index('struct avd_backend_ops {')]
    source = (ROOT / 'avd-queue.c').read_text()
    legacy = (ROOT / 'avd-v4l2.c').read_text()
    code = out / 'dispatch.c'
    code.write_text(PRELUDE + frame + BOUNDARY + '\n#include "avd-queue-internal.h"\n' +
                    function(CORE.read_text(), 'v4l2_m2m_get_curr_priv') +
                    function(CORE.read_text(), 'v4l2_m2m_job_finish_detach') +
                    function(CORE.read_text(), 'v4l2_m2m_buf_done_and_job_finish') +
                    function(legacy, 'avd_job_finish_no_pm') + function(legacy, 'avd_job_finish') +
                    function(legacy, 'avd_m2m_queue_cleanup') + function(legacy, 'avd_start_streaming') +
                    'static void open_context(struct avd_ctx *ctx)\n{\n' + (opened[0] if opened else '') + '}\n' +
                    function(source, 'avd_frame_collect_dst_dbufs') +
                    function(source, 'avd_unlock_dst_resvs') +
                    function(source, 'avd_lock_dst_resvs') +
                    function(source, 'avd_create_dst_fence') +
                    function(source, 'avd_frame_signal_dst_fence') +
                    function(source, 'avd_reset_queue') +
                    function(source, 'avd_send_frame') +
                    function(source, 'avd_frame_complete') +
                    function(source, 'avd_retire') +
                    function(source, 'avd_active_inflight') +
                    function(source, 'avd_queue_submit_work') +
                    function(source, 'avd_ctx_has_frames') +
                    function(source, 'avd_ctx_has_preparing') +
                    function(source, 'avd_queue_drain') +
                    function(source, 'avd_frame_vp_complete') + function(source, 'avd_retire_vp') +
                    WORKER_BOUNDARY + function(source, 'avd_queue_worker') +
                    function((ROOT / 'avd-backend-queue.c').read_text(), 'avd_qfw_fail_all') +
                    function(source, 'avd_queue_ready') + VP_MAIN + MAIN.replace(' puts("PASS: production dispatch', ' check_vp_events();\n puts("PASS: production dispatch'))
    exe = out / 'dispatch-test'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                    '-Wno-unused-parameter', '-pthread', '-fsanitize=address,undefined',
                    '-g', '-I' + str(HERE / 'include'),
                    '-I' + str(ROOT), str(code), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    main()
