/* SPDX-License-Identifier: (GPL-2.0-only OR MIT) WITH Linux-syscall-note */
/*
 * Copyright (C) Aurora Silicon Contributors
 *
 * Aurora GPU UAPI v2.0 — clean-slate Apple Silicon AGX DRM UAPI.
 *
 * Design invariants (always-on, never feature-negotiated):
 * - Async shared-memory submission rings mapped per queue (zero payload copy_from_user).
 * - Read-only per-VM status page and per-queue progress page (zero status/query ioctls).
 * - Split 64-bit TA/fragment queue-ordinal dependencies and hardware cross-queue waits.
 * - Async, single-lock, single-TLBI batched VM_BIND with native zero/scratch sparse tiles.
 * - Per-packet commit in KICK: zero-commit refusal leaves queue and out_syncs untouched;
 *   partial-commit failure drops tail packets and leaves out_syncs unsignalled (see
 *   struct drm_aurora_kick).
 * - Cumulative timeline syncobj outputs and kernel-side duplicate-wait coalescing.
 * - Native multi-pair render and multi-channel compute scheduling in kernel.
 */

#ifndef _AURORA_DRM_H_
#define _AURORA_DRM_H_

#include "drm.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define DRM_AURORA_UAPI_VERSION_MAJOR 2
#define DRM_AURORA_UAPI_VERSION_MINOR 0

/* IOCTL command numbers (relative to DRM_COMMAND_BASE) */
#define DRM_AURORA_GET_INFO		0x00
#define DRM_AURORA_GET_TIME		0x01
#define DRM_AURORA_VM_CREATE		0x02
#define DRM_AURORA_VM_DESTROY		0x03
#define DRM_AURORA_VM_BIND		0x04
#define DRM_AURORA_GEM_CREATE		0x05
#define DRM_AURORA_GEM_USERPTR		0x06
#define DRM_AURORA_GEM_MMAP_OFFSET	0x07
#define DRM_AURORA_GEM_CONTROL		0x08
#define DRM_AURORA_QUEUE_CREATE		0x09
#define DRM_AURORA_QUEUE_DESTROY	0x0a
#define DRM_AURORA_KICK			0x0b

/* =========================================================================
 * Device Info (GET_INFO)
 * ========================================================================= */

/**
 * Dynamic device capabilities — strictly runtime/SKU properties that cannot
 * be derived from (gpu_generation, hal_generation) or numeric limits.
 */
enum drm_aurora_cap_flags {
	DRM_AURORA_CAP_SOFT_FAULTS	= 1ULL << 0,
	DRM_AURORA_CAP_COMPUTE_ONLY	= 1ULL << 1,
	DRM_AURORA_CAP_RAY_TRAVERSAL	= 1ULL << 2,
	DRM_AURORA_CAP_HIGH_PRIORITY	= 1ULL << 3,
};

/**
 * Backward-compatible extensions reported in drm_aurora_device_info.feat_compat.
 *
 * DRM_AURORA_FEAT_COMPUTE_RESOURCES: DRM_AURORA_PKT_COMPUTE packets accept one
 * DRM_AURORA_SUB_RESOURCES sub-block listing the storage of every linked
 * dispatch in the command stream (struct drm_aurora_sub_resources followed by
 * struct drm_aurora_compute_program entries). The kernel sizes the queue's
 * private-memory pool and the dispatch resource words from it. Without this
 * bit, any DRM_AURORA_SUB_RESOURCES sub-block is refused with EOPNOTSUPP.
 */
enum drm_aurora_feat_compat_flags {
	DRM_AURORA_FEAT_COMPUTE_RESOURCES	= 1ULL << 0,
};

enum drm_aurora_sched_tier {
	DRM_AURORA_TIER_CLASSIC		= 1, /* M1/M2 (27.2), M3, M4 base */
	DRM_AURORA_TIER_SKSM_HAL200	= 2, /* M4 Pro/Max, A18 Pro */
	DRM_AURORA_TIER_SKSM_HAL300	= 3, /* M5 series */
	DRM_AURORA_TIER_SKSM_HAL400	= 4, /* M6 series */
};

struct drm_aurora_device_info {
	/** Input: size of caller buffer. Output: bytes written by kernel. */
	__u32 size;
	__u32 flags;

	/* Silicon & firmware identity */
	__u32 gpu_generation;		/* 13, 14, 15, 16, 17, 18 */
	__u32 gpu_variant;		/* ASCII 'G', 'P', 'S', 'C', 'D' */
	__u32 gpu_revision;		/* Silicon revision (A0, B0, B1, ...) */
	__u32 hal_generation;		/* 100 (classic), 200, 300, 400 */
	__u32 chip_id;			/* e.g. 0x6050, 0x8140, 0x6030 */
	__u32 sched_tier;		/* enum drm_aurora_sched_tier */

	__u32 fw_abi_major;		/* e.g. 26 or 27 */
	__u32 fw_abi_minor;		/* e.g. 6 or 2 */
	__u32 fw_abi_patch;		/* e.g. 2 or 0 */
	__u32 pad0;

	/* Dynamic hardware topology (from DT/ADT, never hardcoded) */
	__u32 num_dies;
	__u32 num_clusters_total;
	__u32 num_cores_per_cluster;
	__u32 num_frags_per_cluster;
	__u32 num_gps_per_cluster;
	__u32 num_cores_total;
	__u64 core_masks[64];

	/* Virtual address geometry & page size */
	__u32 vm_page_size;		/* 16384 */
	__u32 max_tile_buffer_bytes;	/* 32768, 49152, 65536, ... */
	__u64 vm_start;
	__u64 vm_end;
	__u64 vm_kernel_min_size;
	__u64 sparse_ro_offset;		/* Non-zero if HW uses split RO sparse shadow */

	/* Scheduling & memory limits */
	__u32 max_queues;
	__u32 max_in_flight;
	__u32 max_mesh_workgroups;
	__u32 min_submit_ring_bytes;
	__u32 max_submit_ring_bytes;
	__u32 default_submit_ring_bytes;
	__u64 memory_limit;
	__u64 client_memory_limit;
	__u64 timestamp_freq_hz;

	/* Dynamic capabilities & forward-compatible extension masks */
	__u64 caps;			/* enum drm_aurora_cap_flags */
	__u64 feat_compat;		/* Optional backward-compatible extensions */
	__u64 feat_incompat;		/* Breaking extensions (0 in v2.0) */
};

struct drm_aurora_get_time {
	__u64 flags;			/* MBZ */
	__u64 gpu_timestamp;		/* Monotonic counter in timestamp_freq_hz ticks */
	__u64 tv_nsec;			/* Scaled monotonic nanoseconds */
};

/* =========================================================================
 * Virtual Memory (VM_CREATE / VM_DESTROY / VM_BIND)
 * ========================================================================= */

enum drm_aurora_vm_status_code {
	DRM_AURORA_VM_STATUS_OK		= 0,
	DRM_AURORA_VM_STATUS_FAULT	= 1,
	DRM_AURORA_VM_STATUS_TIMEOUT	= 2,
	DRM_AURORA_VM_STATUS_KILLED	= 3,
	DRM_AURORA_VM_STATUS_LOST	= 4,
};

/**
 * Read-only 16 KiB page mapped by userspace via status_mmap_offset from VM_CREATE.
 * Updated atomically by the kernel on fault/recovery without any ioctl.
 */
struct drm_aurora_vm_status_page {
	__u32 status;			/* enum drm_aurora_vm_status_code */
	__u32 fault_count;
	__u64 last_fault_va;
	__u32 last_fault_unit;
	__u32 last_fault_flags;
	__u64 reset_generation;
};

struct drm_aurora_vm_create {
	__u64 kernel_start;		/* Reserved kernel/FW VA range start (0 = auto) */
	__u64 kernel_end;		/* Reserved kernel/FW VA range end (0 = auto) */
	__u32 flags;			/* MBZ */
	__u32 vm_id;			/* Output: created VM ID */
	__u64 status_mmap_offset;	/* Output: mmap offset for RO drm_aurora_vm_status_page */
};

struct drm_aurora_vm_destroy {
	__u32 vm_id;
	__u32 flags;			/* MBZ */
};

enum drm_aurora_vm_bind_op_type {
	DRM_AURORA_VM_BIND_OP_MAP		= 0,
	DRM_AURORA_VM_BIND_OP_UNMAP		= 1,
	DRM_AURORA_VM_BIND_OP_MAP_SINGLE_PAGE	= 2,
	DRM_AURORA_VM_BIND_OP_MAP_ZERO		= 3, /* Kernel-owned sparse zero tile (no BO) */
	DRM_AURORA_VM_BIND_OP_MAP_SCRATCH	= 4, /* Kernel-owned sparse sink tile (no BO) */
};

enum drm_aurora_vm_bind_prot {
	DRM_AURORA_VM_PROT_READ		= 1U << 0,
	DRM_AURORA_VM_PROT_WRITE	= 1U << 1,
	DRM_AURORA_VM_PROT_CACHED	= 1U << 2,
};

struct drm_aurora_vm_bind_op {
	__u32 op;			/* enum drm_aurora_vm_bind_op_type */
	__u32 prot;			/* enum drm_aurora_vm_bind_prot */
	__u32 handle;			/* GEM handle (0 for UNMAP/ZERO/SCRATCH) */
	__u32 pad;
	__u64 bo_offset;		/* Page-aligned offset in BO */
	__u64 va;			/* Page-aligned GPU virtual address */
	__u64 size;			/* Page-aligned mapping length in bytes */
};

/* =========================================================================
 * Sync Objects (Shared by VM_BIND and KICK)
 * ========================================================================= */

enum drm_aurora_sync_type {
	DRM_AURORA_SYNC_SYNCOBJ			= 0,
	DRM_AURORA_SYNC_TIMELINE_SYNCOBJ	= 1,
	DRM_AURORA_SYNC_TIMELINE_CUMULATIVE	= 2,
};

struct drm_aurora_sync {
	__u32 sync_type;		/* enum drm_aurora_sync_type */
	__u32 handle;			/* drm_syncobj handle */
	__u64 timeline_value;		/* 0 for binary syncobj */
};

struct drm_aurora_vm_bind {
	__u32 vm_id;
	__u32 flags;			/* MBZ */
	__u32 num_ops;
	__u32 op_stride;		/* sizeof(struct drm_aurora_vm_bind_op) */
	__u64 ops_ptr;			/* Pointer to drm_aurora_vm_bind_op[num_ops] */
	__u32 in_sync_count;
	__u32 out_sync_count;
	__u64 syncs_ptr;		/* Pointer to drm_aurora_sync[in + out] */
};

/* =========================================================================
 * Buffer Objects (GEM_CREATE / GEM_USERPTR / GEM_MMAP_OFFSET / GEM_CONTROL)
 * ========================================================================= */

enum drm_aurora_gem_flags {
	DRM_AURORA_GEM_WRITEBACK	= 1U << 0,
	DRM_AURORA_GEM_VM_PRIVATE	= 1U << 1,
	DRM_AURORA_GEM_BIND_ON_CREATE	= 1U << 2, /* Atomic create + bind into vm_id */
	DRM_AURORA_GEM_USERPTR_RO	= 1U << 3,
};

struct drm_aurora_gem_create {
	__u64 size;
	__u32 flags;			/* enum drm_aurora_gem_flags */
	__u32 vm_id;			/* Required if VM_PRIVATE or BIND_ON_CREATE */
	__u64 bind_va;			/* Optional initial GPU VA if BIND_ON_CREATE */
	__u64 bind_ro_shadow_va;	/* Optional RO sparse shadow VA (0 = none) */
	__u32 bind_prot;		/* enum drm_aurora_vm_bind_prot */
	__u32 handle;			/* Output: GEM handle */
};

struct drm_aurora_gem_userptr {
	__u64 userptr;			/* Page-aligned userspace VA */
	__u64 size;			/* Page-aligned size */
	__u32 flags;			/* enum drm_aurora_gem_flags */
	__u32 vm_id;			/* Owning VM */
	__u64 bind_va;			/* Optional initial GPU VA if BIND_ON_CREATE */
	__u32 bind_prot;		/* enum drm_aurora_vm_bind_prot */
	__u32 handle;			/* Output: GEM handle */
};

struct drm_aurora_gem_mmap_offset {
	__u32 handle;
	__u32 flags;			/* MBZ */
	__u64 offset;			/* Output: mmap offset */
};

enum drm_aurora_gem_control_op {
	DRM_AURORA_GEM_CTRL_MADVISE_WILLNEED	= 0,
	DRM_AURORA_GEM_CTRL_MADVISE_DONTNEED	= 1,
	DRM_AURORA_GEM_CTRL_RESIDENCY_NORMAL	= 2,
	DRM_AURORA_GEM_CTRL_RESIDENCY_KEEP	= 3,
};

struct drm_aurora_gem_control {
	__u32 handle;
	__u32 op;			/* enum drm_aurora_gem_control_op */
	__u32 retained;			/* Output: 1 if backing pages retained (MADVISE) */
	__u32 pad;
};

/* =========================================================================
 * Queues, Shared Submission Ring & RO Progress Page (QUEUE_CREATE / KICK)
 * ========================================================================= */

enum drm_aurora_queue_priority {
	DRM_AURORA_PRIORITY_LOW		= 0,
	DRM_AURORA_PRIORITY_NORMAL	= 1,
	DRM_AURORA_PRIORITY_HIGH	= 2,
	DRM_AURORA_PRIORITY_REALTIME	= 3,
};

/**
 * Read-only 16 KiB page mapped by userspace via progress_mmap_offset.
 * Updated directly in raw hard-IRQ upon hardware stamp retirement.
 */
struct drm_aurora_queue_progress {
	__u64 completed_seq;		/* Monotonic completed sequence (all engines) */
	__u64 completed_render_seq;	/* Monotonic completed render (3D) sequence */
	__u64 completed_compute_seq;	/* Monotonic completed compute (CDM) sequence */
	__u32 ring_cons;		/* Kernel consumer byte offset in submit ring */
	__u32 status;			/* 0 = OK, else enum drm_aurora_vm_status_code */
	__u64 last_gpu_timestamp;	/* Latest hardware completion counter */
};

/**
 * Header occupying page 0 of the RW shared submission ring (ring_mmap_offset).
 * Command packets occupy bytes [16384, 16384 + ring_mask + 1).
 */
#define DRM_AURORA_RING_DATA_OFFSET 16384

enum drm_aurora_ring_hdr_flags {
	DRM_AURORA_RING_FLAG_NEEDS_KICK	= 1U << 0,
};

struct drm_aurora_submit_ring_hdr {
	__u32 prod;			/* Userspace monotonic byte offset (release store) */
	__u32 ring_mask;		/* ring_data_bytes - 1 (power of 2) */
	__u32 flags;			/* Kernel-written hint flags */
	__u32 reserved;
};

struct drm_aurora_queue_create {
	__u32 vm_id;
	__u32 priority;			/* enum drm_aurora_queue_priority */
	__u32 flags;			/* MBZ */
	__u32 compute_timeout_ms;	/* 0 = driver default */
	__u64 usc_exec_base;		/* Base GPU VA for USC shader programs */
	__u32 ring_bytes;		/* Requested ring data bytes (power of 2, 0 = default) */
	__u32 queue_id;			/* Output: queue ID */
	__u64 ring_mmap_offset;		/* Output: RW mmap offset for submit ring */
	__u64 progress_mmap_offset;	/* Output: RO mmap offset for progress page */
};

struct drm_aurora_queue_destroy {
	__u32 queue_id;
	__u32 flags;			/* MBZ */
};

/**
 * Lightweight 32-byte doorbell ioctl.
 *
 * Drains newly written packets in the shared submission ring up to
 * @prod_bytes (at most 32 packets per ioctl) and attaches optional
 * cross-process/dmabuf syncobjs.
 *
 * Per-packet commit and partial-failure contract:
 * - The kernel advances progress->ring_cons after each packet that is
 *   committed to hardware, so a failure on a later packet never replays
 *   packets that were already committed.
 * - When DRM_IOCTL_AURORA_KICK returns an error, the kernel does NOT
 *   attach or signal any out_syncs from that call:
 *   * If progress->ring_cons did not advance (zero packets committed),
 *     both the queue state and out_syncs are untouched and userspace
 *     may rewind its ring producer offset.
 *   * If progress->ring_cons advanced (partial commit), packets before
 *     progress->ring_cons are already in flight on the GPU and unconsumed
 *     tail packets between progress->ring_cons and prod_bytes were not
 *     submitted. Userspace must resync its producer offset to
 *     progress->ring_cons (dropping the unconsumed tail) rather than
 *     rewinding behind ring_cons. A subsequent zero-packet flush KICK
 *     (prod_bytes == progress->ring_cons) attaches the queue's cumulative
 *     completion fence for already-committed work only; a signalled
 *     out_sync from such a flush indicates completion of committed prefix
 *     packets, NOT execution of the dropped tail, so userspace must
 *     report the submission error and treat the VM/device as lost rather
 *     than consuming outputs of dropped packets.
 */
struct drm_aurora_kick {
	__u32 queue_id;
	__u32 prod_bytes;		/* Target monotonic ring producer offset */
	__u32 in_sync_count;
	__u32 out_sync_count;
	__u64 syncs_ptr;		/* Pointer to drm_aurora_sync[in + out] (may be 0) */
	__u64 flags;			/* MBZ */
};

/* =========================================================================
 * Shared-Ring Command Packets & TLV Sub-Blocks (Zero Dead Bytes)
 * ========================================================================= */

/*
 * Largest packet (header, body and every sub-block) the kernel decodes;
 * a larger drm_aurora_pkt_hdr.size_bytes is refused with EINVAL.
 */
#define DRM_AURORA_MAX_PKT_BYTES	4096

enum drm_aurora_pkt_type {
	DRM_AURORA_PKT_NOP		= 0, /* Ring-wrap padding */
	DRM_AURORA_PKT_RENDER		= 1,
	DRM_AURORA_PKT_COMPUTE		= 2,
};

struct drm_aurora_pkt_hdr {
	__u16 type;			/* enum drm_aurora_pkt_type */
	__u16 flags;			/* Packet-specific flags or sub-block count */
	__u32 size_bytes;		/* Total packet size incl. header + TLV sub-blocks (8B aligned) */
};

enum drm_aurora_sub_type {
	DRM_AURORA_SUB_RESOURCES	= 1, /* Unified M5/M6 shader/SMA resource demand */
	DRM_AURORA_SUB_RAY_QUERY	= 2, /* Dynamic RT scratch / intersection state */
	DRM_AURORA_SUB_TIMESTAMPS	= 3, /* Direct GPU BO VA timestamp writes */
	DRM_AURORA_SUB_ATTACHMENTS	= 4, /* Render-target footprint / hash hints */
	DRM_AURORA_SUB_CROSS_QUEUE_WAIT	= 5, /* Direct intra-VM GPU-side queue wait */
};

struct drm_aurora_sub_hdr {
	__u16 type;			/* enum drm_aurora_sub_type */
	__u16 count;			/* Element count or subtype */
	__u32 size_bytes;		/* Total sub-block bytes incl. header (8B aligned) */
};

/* Shader program stage pair with native 64-bit resource spec (no _hi split!) */
struct drm_aurora_usc_stage {
	__u32 usc_offset;
	__u32 pad;
	__u64 rsrc_spec;
};

enum drm_aurora_render_flags {
	DRM_AURORA_RENDER_VERTEX_SCRATCH	= 1U << 0,
	DRM_AURORA_RENDER_PROCESS_EMPTY_TILES	= 1U << 1,
	DRM_AURORA_RENDER_NO_VERTEX_CLUSTERING	= 1U << 2,
	DRM_AURORA_RENDER_DBIAS_IS_INT		= 1U << 3,
	DRM_AURORA_RENDER_FEW_PRIMITIVES	= 1U << 4,
	DRM_AURORA_RENDER_SHADER_WRITES		= 1U << 5,
	DRM_AURORA_RENDER_WHOLE_ATTACHMENTS	= 1U << 6,
	DRM_AURORA_RENDER_MESH_OUTPUT		= 1U << 7,
};

/**
 * Base render packet (immediately follows drm_aurora_pkt_hdr).
 * Optional TLV sub-blocks follow at offset sizeof(drm_aurora_pkt_hdr) + sizeof(drm_aurora_pkt_render).
 */
struct drm_aurora_pkt_render {
	__u64 seq;			/* Monotonic caller-assigned queue sequence (> 0) */
	__u64 ta_prior_render;		/* 0 = none; else wait for render seq before TA */
	__u64 ta_prior_compute;		/* 0 = none; else wait for compute seq before TA */
	__u64 frag_prior_render;	/* 0 = none; else wait for render seq before 3D */
	__u64 frag_prior_compute;	/* 0 = none; else wait for compute seq before 3D */

	__u64 vdm_ctrl_stream_base;
	__u64 isp_scissor_base;
	__u64 isp_dbias_base;
	__u64 isp_oclqry_base;

	__u64 depth_base;
	__u64 depth_comp_base;
	__u64 stencil_base;
	__u64 stencil_comp_base;
	__u64 zls_ctrl;
	__u64 zls_partial_ctrl;		/* Explicit partial-render ZLS control */
	__u64 ppp_ctrl;
	__u64 ppp_multisamplectl;

	__u32 render_flags;		/* enum drm_aurora_render_flags */
	__u32 width_px;
	__u32 height_px;
	__u16 layers;
	__u16 samples;
	__u16 sample_size_bytes;
	__u8  utile_width_px;
	__u8  utile_height_px;
	__u32 isp_merge_upper_x;
	__u32 isp_merge_upper_y;
	__u32 isp_zls_pixels;
	__u32 depth_stride_bytes;
	__u32 depth_comp_stride_bytes;
	__u32 stencil_stride_bytes;
	__u32 stencil_comp_stride_bytes;
	__u32 depth_clear_value;
	/*
	 * ISP background-object value for the render. Bits 7:0 are the stencil
	 * clear value. If bits 31:8 are zero, the kernel uses 0x300 | bits 7:0;
	 * otherwise it passes the whole value to firmware unchanged.
	 */
	__u32 isp_bgobjvals;
	__u64 rt_hash;			/* Render-target identity hash for multi-pair affinity */

	struct drm_aurora_usc_stage bg;
	struct drm_aurora_usc_stage eot;
	struct drm_aurora_usc_stage partial_bg;
	struct drm_aurora_usc_stage partial_eot;

	__u64 sampler_heap;		/* Optional (0 on bindless HAL300+) */
	__u32 sampler_count;
	__u32 pad_sampler;
};

enum drm_aurora_compute_flags {
	DRM_AURORA_COMPUTE_AS_BUILD		= 1U << 0,
	DRM_AURORA_COMPUTE_USES_MATRIX		= 1U << 1,
	DRM_AURORA_COMPUTE_USES_TEXTURE_STATE	= 1U << 2,
	DRM_AURORA_COMPUTE_VISIBLE_COMPLETION	= 1U << 3,
};

/**
 * Base compute packet (immediately follows drm_aurora_pkt_hdr).
 */
struct drm_aurora_pkt_compute {
	__u64 seq;			/* Monotonic caller-assigned queue sequence (> 0) */
	__u64 prior_render;		/* 0 = none; else wait for render seq */
	__u64 prior_compute;		/* 0 = none; else wait for compute seq */
	__u64 cdm_ctrl_stream_base;
	__u64 cdm_ctrl_stream_end;
	__u32 compute_flags;		/* enum drm_aurora_compute_flags */
	__u32 pad;
	__u64 sampler_heap;		/* Optional (0 on bindless HAL300+) */
	__u32 sampler_count;
	__u32 pad1;
};

/* --- TLV Sub-Block Payloads --- */

struct drm_aurora_sub_timestamps {
	__u64 ta_start_va;		/* 0 = unused */
	__u64 ta_end_va;
	__u64 frag_start_va;
	__u64 frag_end_va;
	__u64 compute_start_va;
	__u64 compute_end_va;
};

struct drm_aurora_sub_ray_query {
	__u64 scs_layout;
	__u64 cdm_aux_allocation;
	__u64 intersection_program_va;
	__u64 intersection_data_va;
	__u32 intersection_flags;
	__u32 pad;
};

/**
 * DRM_AURORA_SUB_RESOURCES payload.
 *
 * On a DRM_AURORA_PKT_COMPUTE packet of a device reporting
 * DRM_AURORA_FEAT_COMPUTE_RESOURCES: sma_units, mesh_storage_bytes,
 * task_storage_bytes and scratch_bytes must be zero, program_count is at
 * least 1, the sub-block header's count equals program_count, and exactly
 * program_count struct drm_aurora_compute_program entries follow (the whole
 * packet stays within DRM_AURORA_MAX_PKT_BYTES). At most one such sub-block
 * per packet. Anything else is refused with EINVAL; the sub-block on any
 * other packet type or device is refused with EOPNOTSUPP.
 */
struct drm_aurora_sub_resources {
	__u32 sma_units;
	__u32 mesh_storage_bytes;
	__u32 task_storage_bytes;
	__u32 scratch_bytes;
	__u64 program_count;
	/* Followed by variable descriptor entries if needed by HAL300/400 */
};

/**
 * struct drm_aurora_compute_program - Storage of one linked compute dispatch.
 *
 * List each distinct dispatch profile of the compute packet's command stream.
 * The kernel evaluates every entry separately and combines their demands
 * before publishing the packet. All sizes are bytes. Mirrors
 * struct drm_asahi_compute_program, padded to 8 bytes.
 */
struct drm_aurora_compute_program {
	__u32 primary_bytes;		/* Per-thread primary storage */
	__u32 secondary_bytes;		/* Per-thread secondary storage */
	__u32 linked_bytes;		/* Additional primary storage after linking */
	__u32 minimum_primary_bytes;	/* Minimum primary storage across variants */
	__u32 threadgroup_bytes;	/* Storage shared by a workgroup */
	__u32 threads;			/* Invocations in a workgroup (> 0) */
	__u32 flags;			/* MBZ */
	__u32 pad;			/* MBZ */
};

struct drm_aurora_attachment_span {
	__u64 base_va;
	__u64 size_bytes;
	__u32 flags;
	__u32 pad;
};

struct drm_aurora_cross_queue_wait {
	__u32 src_queue_id;		/* Another queue in the same VM */
	__u32 stage_mask;		/* bit 0 = TA/compute, bit 1 = fragment */
	__u64 src_seq;			/* Monotonic sequence in src_queue_id */
};

/* =========================================================================
 * IOCTL Definitions
 * ========================================================================= */

/* Note: declared as an enum so Rust bindgen resolves all ioctl constants. */
enum {
	DRM_IOCTL_AURORA_GET_INFO =
		DRM_IOWR(DRM_COMMAND_BASE + DRM_AURORA_GET_INFO, struct drm_aurora_device_info),
	DRM_IOCTL_AURORA_GET_TIME =
		DRM_IOWR(DRM_COMMAND_BASE + DRM_AURORA_GET_TIME, struct drm_aurora_get_time),
	DRM_IOCTL_AURORA_VM_CREATE =
		DRM_IOWR(DRM_COMMAND_BASE + DRM_AURORA_VM_CREATE, struct drm_aurora_vm_create),
	DRM_IOCTL_AURORA_VM_DESTROY =
		DRM_IOW(DRM_COMMAND_BASE + DRM_AURORA_VM_DESTROY, struct drm_aurora_vm_destroy),
	DRM_IOCTL_AURORA_VM_BIND =
		DRM_IOW(DRM_COMMAND_BASE + DRM_AURORA_VM_BIND, struct drm_aurora_vm_bind),
	DRM_IOCTL_AURORA_GEM_CREATE =
		DRM_IOWR(DRM_COMMAND_BASE + DRM_AURORA_GEM_CREATE, struct drm_aurora_gem_create),
	DRM_IOCTL_AURORA_GEM_USERPTR =
		DRM_IOWR(DRM_COMMAND_BASE + DRM_AURORA_GEM_USERPTR, struct drm_aurora_gem_userptr),
	DRM_IOCTL_AURORA_GEM_MMAP_OFFSET =
		DRM_IOWR(DRM_COMMAND_BASE + DRM_AURORA_GEM_MMAP_OFFSET, struct drm_aurora_gem_mmap_offset),
	DRM_IOCTL_AURORA_GEM_CONTROL =
		DRM_IOWR(DRM_COMMAND_BASE + DRM_AURORA_GEM_CONTROL, struct drm_aurora_gem_control),
	DRM_IOCTL_AURORA_QUEUE_CREATE =
		DRM_IOWR(DRM_COMMAND_BASE + DRM_AURORA_QUEUE_CREATE, struct drm_aurora_queue_create),
	DRM_IOCTL_AURORA_QUEUE_DESTROY =
		DRM_IOW(DRM_COMMAND_BASE + DRM_AURORA_QUEUE_DESTROY, struct drm_aurora_queue_destroy),
	DRM_IOCTL_AURORA_KICK =
		DRM_IOW(DRM_COMMAND_BASE + DRM_AURORA_KICK, struct drm_aurora_kick),
};

#if defined(__cplusplus)
}
#endif

#endif /* _AURORA_DRM_H_ */
