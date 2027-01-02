/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Static-key per-stage tracepoints for drm/aurora.
 *
 * `counter` is the CPU virtual counter (`cntvct_el0`, 1 GHz on T8140 / 24 MHz on M5),
 * sharing the system timebase with firmware's 24 MHz `gpu_start`/`gpu_end` ticks.
 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM aurora

#if !defined(AURORA_TRACE_H) || defined(TRACE_HEADER_MULTI_READ)
#define AURORA_TRACE_H

#include <linux/limits.h>
#include <linux/tracepoint.h>

/* KICK lifecycle: phase 0 ioctl entry, 1 published, 2 ioctl return. */
TRACE_EVENT(aurora_kick,
	TP_PROTO(u8 phase, u32 qid, u32 count, s32 result, u64 counter),
	TP_ARGS(phase, qid, count, result, counter),
	TP_STRUCT__entry(
		__field(u8, phase)
		__field(u32, qid)
		__field(u32, count)
		__field(s32, result)
		__field(u64, counter)
	),
	TP_fast_assign(
		__entry->phase = phase;
		__entry->qid = qid;
		__entry->count = count;
		__entry->result = result;
		__entry->counter = counter;
	),
	TP_printk("phase=%u qid=%u count=%u result=%d counter=%llu",
		  __entry->phase, __entry->qid, __entry->count,
		  __entry->result, __entry->counter)
);

/* Doorbell MMIO write: phase 0 before apple_rtkit_send_message, 1 after. */
TRACE_EVENT(aurora_doorbell,
	TP_PROTO(u8 phase, u32 dm, u8 prio, s32 result, u64 counter),
	TP_ARGS(phase, dm, prio, result, counter),
	TP_STRUCT__entry(
		__field(u8, phase)
		__field(u32, dm)
		__field(u8, prio)
		__field(s32, result)
		__field(u64, counter)
	),
	TP_fast_assign(
		__entry->phase = phase;
		__entry->dm = dm;
		__entry->prio = prio;
		__entry->result = result;
		__entry->counter = counter;
	),
	TP_printk("phase=%u dm=%u prio=%u result=%d counter=%llu",
		  __entry->phase, __entry->dm, __entry->prio,
		  __entry->result, __entry->counter)
);

/* Mailbox IRQ event pass: phase 0 handle_msg_irq entry, 1 drain exit. */
TRACE_EVENT(aurora_irq,
	TP_PROTO(u8 phase, u8 is_sec, u8 ep, u64 msg, u64 counter),
	TP_ARGS(phase, is_sec, ep, msg, counter),
	TP_STRUCT__entry(
		__field(u8, phase)
		__field(u8, is_sec)
		__field(u8, ep)
		__field(u64, msg)
		__field(u64, counter)
	),
	TP_fast_assign(
		__entry->phase = phase;
		__entry->is_sec = is_sec;
		__entry->ep = ep;
		__entry->msg = msg;
		__entry->counter = counter;
	),
	TP_printk("phase=%u sec=%u ep=%#x msg=%#llx counter=%llu",
		  __entry->phase, __entry->is_sec, __entry->ep,
		  __entry->msg, __entry->counter)
);

/*
 * VM_BIND stages, one event per stage boundary of one batch: phase 0 ioctl entry, 1 ops copied
 * and BOs looked up, 2 ops validated and their pages resolved, 3 VM lock taken, 4 every table
 * the batch writes into allocated (`PgTable::prepare`), 5 leaf entries written and cleaned
 * (`value`: counter ticks spent in the leaf cleans, which issue `dc cvac` without a barrier),
 * 6 mapping list trimmed and emptied tables unlinked, 7 TLB invalidated (`value`: the ASID, 0
 * if unbound; the invalidation's leading `dsb sy` completes the cleans), 8 lock dropped and
 * tables and BO references released, 9 ioctl return. `pages` is the batch's bytes / page size.
 */
TRACE_EVENT(aurora_vm_bind,
	TP_PROTO(u8 phase, u32 ops, u64 pages, u64 value, s32 result, u64 counter),
	TP_ARGS(phase, ops, pages, value, result, counter),
	TP_STRUCT__entry(
		__field(u8, phase)
		__field(u32, ops)
		__field(u64, pages)
		__field(u64, value)
		__field(s32, result)
		__field(u64, counter)
	),
	TP_fast_assign(
		__entry->phase = phase;
		__entry->ops = ops;
		__entry->pages = pages;
		__entry->value = value;
		__entry->result = result;
		__entry->counter = counter;
	),
	TP_printk("phase=%u ops=%u pages=%llu value=%llu result=%d counter=%llu",
		  __entry->phase, __entry->ops, __entry->pages, __entry->value,
		  __entry->result, __entry->counter)
);

/*
 * A command enters its queue's stamp ring, right before its WorkNode is published to firmware
 * and the doorbell rung (stock's aurora_g17_publish fires right after the doorbell): engine 0
 * render, 1 compute (stock's RENDER/COMPUTE), the firmware queue, the stamp `aurora_complete`
 * reports at its retirement, and its completion fence.
 */
TRACE_EVENT(aurora_publish,
	TP_PROTO(u8 engine, u32 qid, u64 stamp, u64 fence_ctx, u64 fence_seq, u8 barriers,
		 u64 counter),
	TP_ARGS(engine, qid, stamp, fence_ctx, fence_seq, barriers, counter),
	TP_STRUCT__entry(
		__field(u8, engine)
		__field(u32, qid)
		__field(u64, stamp)
		__field(u64, fence_ctx)
		__field(u64, fence_seq)
		__field(u8, barriers)
		__field(u64, counter)
	),
	TP_fast_assign(
		__entry->engine = engine;
		__entry->qid = qid;
		__entry->stamp = stamp;
		__entry->fence_ctx = fence_ctx;
		__entry->fence_seq = fence_seq;
		__entry->barriers = barriers;
		__entry->counter = counter;
	),
	/*
	 * The command's barriers on earlier work of its queue: prior_render and prior_compute (a
	 * compute's, or any stage's of a render), and a render's ta_prior and frag_prior (1 on
	 * the queue's renders, 2 on its compute).
	 */
	TP_printk("engine=%u qid=%u stamp=%llu fence=%llu:%llu prior_render=%u prior_compute=%u ta_prior=%u frag_prior=%u counter=%llu",
		  __entry->engine, __entry->qid, __entry->stamp,
		  __entry->fence_ctx, __entry->fence_seq,
		  __entry->barriers & 1, (__entry->barriers >> 1) & 1,
		  (__entry->barriers >> 2) & 3, (__entry->barriers >> 4) & 3,
		  __entry->counter)
);

/*
 * A command kept for the backlog worker, at its KICK or put back by the worker: queue @uq,
 * QID @qid, @engine (0 render, 1 compute), its @index in its kick, the @reason
 * (KeepReason: 0 waits, 1 inputs, 2 behind-engine, 3 window, 4 pool, 5 ts-barrier, 6 build,
 * 7 fw-settle, 9 room, 10 classic-slot, 11 replay), the fence it waits for
 * (0:0 for none) and its engine's slot depth. Nothing on the inline path.
 */
TRACE_EVENT(aurora_keep,
	TP_PROTO(u32 uq, u32 qid, u8 engine, u32 index, u8 reason, u64 fence_ctx,
		 u64 fence_seq, u32 depth, u64 counter),
	TP_ARGS(uq, qid, engine, index, reason, fence_ctx, fence_seq, depth, counter),
	TP_STRUCT__entry(
		__field(u32, uq)
		__field(u32, qid)
		__field(u8, engine)
		__field(u32, index)
		__field(u8, reason)
		__field(u64, fence_ctx)
		__field(u64, fence_seq)
		__field(u32, depth)
		__field(u64, counter)
	),
	TP_fast_assign(
		__entry->uq = uq;
		__entry->qid = qid;
		__entry->engine = engine;
		__entry->index = index;
		__entry->reason = reason;
		__entry->fence_ctx = fence_ctx;
		__entry->fence_seq = fence_seq;
		__entry->depth = depth;
		__entry->counter = counter;
	),
	TP_printk("uq=%u qid=%u engine=%u index=%u reason=%u fence=%llu:%llu depth=%u counter=%llu",
		  __entry->uq, __entry->qid, __entry->engine, __entry->index,
		  __entry->reason, __entry->fence_ctx, __entry->fence_seq,
		  __entry->depth, __entry->counter)
);

/* Command retirement: firmware 24 MHz gpu_start/gpu_end + fence context:seqno. */
TRACE_EVENT(aurora_complete,
	TP_PROTO(u32 qid, u64 stamp, u64 hw_stamp, u64 gpu_start, u64 gpu_end,
		 u64 fence_ctx, u64 fence_seq, u64 counter),
	TP_ARGS(qid, stamp, hw_stamp, gpu_start, gpu_end, fence_ctx, fence_seq,
		counter),
	TP_STRUCT__entry(
		__field(u32, qid)
		__field(u64, stamp)
		__field(u64, hw_stamp)
		__field(u64, gpu_start)
		__field(u64, gpu_end)
		__field(u64, fence_ctx)
		__field(u64, fence_seq)
		__field(u64, counter)
	),
	TP_fast_assign(
		__entry->qid = qid;
		__entry->stamp = stamp;
		__entry->hw_stamp = hw_stamp;
		__entry->gpu_start = gpu_start;
		__entry->gpu_end = gpu_end;
		__entry->fence_ctx = fence_ctx;
		__entry->fence_seq = fence_seq;
		__entry->counter = counter;
	),
	TP_printk("qid=%u stamp=%llu hw=%llu gpu=%llu..%llu fence=%llu:%llu counter=%llu",
		  __entry->qid, __entry->stamp, __entry->hw_stamp,
		  __entry->gpu_start, __entry->gpu_end,
		  __entry->fence_ctx, __entry->fence_seq, __entry->counter)
);

/* GPU memory accounting refusal at the failed atomic limit check. */
TRACE_EVENT(aurora_memory_refused,
	TP_PROTO(u64 bytes, u64 used, u64 kernel, u64 limit,
		 bool device, bool unreclaimable, bool transfer),
	TP_ARGS(bytes, used, kernel, limit, device, unreclaimable, transfer),
	TP_STRUCT__entry(
		__field(u64, bytes)
		__field(u64, used)
		__field(u64, kernel)
		__field(u64, limit)
		__field(bool, device)
		__field(bool, unreclaimable)
		__field(bool, transfer)
		__field(bool, overflow)
	),
	TP_fast_assign(
		__entry->bytes = bytes;
		__entry->used = used;
		__entry->kernel = kernel;
		__entry->limit = limit;
		__entry->device = device;
		__entry->unreclaimable = unreclaimable;
		__entry->transfer = transfer;
		__entry->overflow = bytes > U64_MAX - used;
	),
	TP_printk("op=%s scope=%s budget=%s bytes=%llu used=%llu kernel=%llu limit=%llu overflow=%d",
		  __entry->transfer ? "transfer" : "reserve",
		  __entry->device ? "device" : "client",
		  __entry->unreclaimable ? "unreclaimable" : "committed",
		  __entry->bytes, __entry->used, __entry->kernel, __entry->limit,
		  __entry->overflow)
);

/* SKSM pool placement or growth refusal. */
TRACE_EVENT(aurora_pool_refused,
	TP_PROTO(u64 req_bytes, u32 req_blocks, u64 old_bytes,
		 u64 arena_used, u64 arena_largest_free,
		 u32 arena_count, bool render, bool sibling, s32 err),
	TP_ARGS(req_bytes, req_blocks, old_bytes, arena_used, arena_largest_free,
		arena_count, render, sibling, err),
	TP_STRUCT__entry(
		__field(u64, req_bytes)
		__field(u32, req_blocks)
		__field(u64, old_bytes)
		__field(u64, arena_used)
		__field(u64, arena_largest_free)
		__field(u32, arena_count)
		__field(bool, render)
		__field(bool, sibling)
		__field(s32, err)
	),
	TP_fast_assign(
		__entry->req_bytes = req_bytes;
		__entry->req_blocks = req_blocks;
		__entry->old_bytes = old_bytes;
		__entry->arena_used = arena_used;
		__entry->arena_largest_free = arena_largest_free;
		__entry->arena_count = arena_count;
		__entry->render = render;
		__entry->sibling = sibling;
		__entry->err = err;
	),
	TP_printk("engine=%s role=%s req_bytes=%llu req_blocks=%u old_bytes=%llu arena_used=%llu arena_largest_free=%llu arena_count=%u err=%d",
		  __entry->render ? "render" : "compute",
		  __entry->sibling ? "sibling" : "primary",
		  __entry->req_bytes, __entry->req_blocks, __entry->old_bytes,
		  __entry->arena_used, __entry->arena_largest_free,
		  __entry->arena_count, __entry->err)
);

/* Evicted private BO restore failure in Vm::enter_gpu(). */
TRACE_EVENT(aurora_restore_failed,
	TP_PROTO(u64 bytes, u32 vm_id, bool bounded_reclaim, u32 gfp_mask, s32 err),
	TP_ARGS(bytes, vm_id, bounded_reclaim, gfp_mask, err),
	TP_STRUCT__entry(
		__field(u64, bytes)
		__field(u32, vm_id)
		__field(bool, bounded_reclaim)
		__field(u32, gfp_mask)
		__field(s32, err)
	),
	TP_fast_assign(
		__entry->bytes = bytes;
		__entry->vm_id = vm_id;
		__entry->bounded_reclaim = bounded_reclaim;
		__entry->gfp_mask = gfp_mask;
		__entry->err = err;
	),
	TP_printk("vm=%u bytes=%llu bounded=%d gfp=%#x err=%d",
		  __entry->vm_id, __entry->bytes, __entry->bounded_reclaim,
		  __entry->gfp_mask, __entry->err)
);

#endif

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH .
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE trace
#include <trace/define_trace.h>
